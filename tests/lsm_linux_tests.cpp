#include "lsm/app_registry.hpp"
#include "lsm/host_probe.hpp"
#include "lsm/paths.hpp"
#include "lsm/qmp_unix.hpp"
#include "lsm/services.hpp"
#include "lsm/shell_integration.hpp"
#include "lsm/disk_import.hpp"
#include "lsm/vm_import.hpp"
#include "lsm/fresh_install.hpp"
#include "lsm/install_progress.hpp"
#include "lsm/vm_install.hpp"
#include "lsm/guest_session_policy.hpp"
#include "lsm/guest_app_sync.hpp"
#include "lsm/setup_options.hpp"
#include "lsm/smbios.hpp"
#include "lsm/provisioner.hpp"
#include "lsm/tcc_grant.hpp"
#include "lsm/compositor.hpp"
#include "lsm/updater.hpp"
#include "lsm/vm_manager.hpp"
#include "lsm/webdav_server.hpp"
#include "lsm/shared_folders_linux.hpp"
#include "lsm/usb_devices_linux.hpp"
#include "lsm/graphical_session_linux.hpp"
#include <arpa/inet.h>
#include <cassert>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>
namespace fs=std::filesystem;
static int failures=0;
#define CHECK(x) do{if(!(x)){std::cerr<<"FAIL "<<__LINE__<<": "<<#x<<"\n";++failures;}}while(0)
static std::string http_get(uint16_t port,const std::string& path){
 int s=socket(AF_INET,SOCK_STREAM,0);sockaddr_in a{};a.sin_family=AF_INET;a.sin_port=htons(port);a.sin_addr.s_addr=htonl(INADDR_LOOPBACK);
 if(connect(s,reinterpret_cast<sockaddr*>(&a),sizeof(a))!=0){close(s);return {};}
 std::string req="PROPFIND "+path+" HTTP/1.1\r\nHost: x\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
 send(s,req.data(),req.size(),0);std::string r;char b[4096];ssize_t n;while((n=recv(s,b,sizeof(b),0))>0)r.append(b,n);close(s);return r;
}
int main(){
 auto root=fs::temp_directory_path()/("lsm-linux-test-"+std::to_string(getpid()));
 fs::create_directories(root);setenv("LSM_ROOT",root.string().c_str(),1);
 CHECK(lsm::core::resolve_lsm_root()==root.string());
 // Isolation overrides (second instance beside the default VM).
 setenv("LSM_VM_NAME","lsm-verify",1);setenv("LSM_SSH_PORT","12222",1);
 setenv("LSM_AGENT_PORT","14445",1);setenv("LSM_MANAGER_PORT","27421",1);
 setenv("LSM_WEBDAV_PORT","27422",1);
 CHECK(lsm::core::resolve_vm_name()=="lsm-verify");
 CHECK(lsm::core::resolve_ssh_port()==12222);
 CHECK(lsm::core::resolve_agent_port()==14445);
 CHECK(lsm::core::resolve_manager_port()==27421);
 CHECK(lsm::core::resolve_webdav_port()==27422);
 CHECK(lsm::core::resolve_vm_dir(root.string())==
       (root/"runtime"/"reims-ctl"/"vms"/"lsm-verify").string());
 {lsm::core::VmConfig iso;CHECK(iso.name=="lsm-verify");
  CHECK(iso.ssh_forward_port==12222);CHECK(iso.agent_port==14445);
  CHECK(iso.system_disk.find("lsm-verify")!=std::string::npos);}
 setenv("XDG_DATA_HOME",(root/"xdg-empty").string().c_str(),1);
 setenv("LSM_VM_NAME","../escape",1);setenv("LSM_SSH_PORT","80",1);
 CHECK(lsm::core::resolve_vm_name()=="lsm-default");
 CHECK(lsm::core::resolve_ssh_port()==2222);
 setenv("LSM_VM_NAME","lsm-verify",1);setenv("LSM_SSH_PORT","12222",1);
 {auto xdg=root/"xdg-data";fs::create_directories(xdg);
  setenv("XDG_DATA_HOME",xdg.string().c_str(),1);
  setenv("XDG_DESKTOP_DIR",(root/"no-desktop").string().c_str(),1);
  std::string out;
  CHECK(lsm::runtime::create_app_start_menu_shortcut(
      "Verify App","com.example.Verify","",out));
  CHECK(out.find("lsm-lsm-verify-com.example.Verify.desktop")!=std::string::npos);
  std::ifstream f(out);std::string body((std::istreambuf_iterator<char>(f)),
                                        std::istreambuf_iterator<char>());
  CHECK(body.find("LSM_VM_NAME=\"lsm-verify\"")!=std::string::npos);
  CHECK(body.find("LSM_SSH_PORT=\"12222\"")!=std::string::npos);
  CHECK(body.find("LSM_AGENT_PORT=\"14445\"")!=std::string::npos);
  // Explicit per-app desktop shortcut: desktop folder only, and
  // only when requested (apps-sync creates none).
  auto desk=root/"explicit-desktop";fs::create_directories(desk);
  setenv("XDG_DESKTOP_DIR",desk.string().c_str(),1);
  std::string dpath;
  CHECK(lsm::runtime::create_app_desktop_shortcut(
      "Verify App","com.example.Verify","",dpath));
  CHECK(fs::exists(dpath));
  CHECK(dpath.find("explicit-desktop")!=std::string::npos);
  CHECK((fs::status(dpath).permissions()&fs::perms::owner_exec)!=fs::perms::none);}
 { // Manager desktop shortcut: real desktop via user-dirs even when the
   // isolated XDG_DESKTOP_DIR points inside the LSM root; isolated env is
   // embedded; idempotent; a foreign same-name file is never overwritten.
  auto home=root/"home";auto desk=home/"MyDesktop";
  fs::create_directories(home/".config");fs::create_directories(desk);
  {std::ofstream(home/".config/user-dirs.dirs")
     <<"XDG_DESKTOP_DIR=\"$HOME/MyDesktop\"\n";}
  const char* old_home=std::getenv("HOME");
  setenv("HOME",home.string().c_str(),1);
  setenv("XDG_DESKTOP_DIR",(root/"Desktop").string().c_str(),1);
  std::string path,err;
  CHECK(lsm::runtime::create_manager_desktop_shortcut(path,err));
  CHECK(path.find("MyDesktop")!=std::string::npos);
  CHECK(path.find("lsm-verify")!=std::string::npos);
  {std::ifstream f(path);std::string body((std::istreambuf_iterator<char>(f)),
                                          std::istreambuf_iterator<char>());
   CHECK(body.find("[Desktop Entry]")!=std::string::npos);
   CHECK(body.find("Name=Linux Subsystem for macOS")!=std::string::npos);
   CHECK(body.find("LSM_ROOT=")!=std::string::npos);
   CHECK(body.find("LSM_MANAGER_PORT=\"27421\"")!=std::string::npos);
   CHECK(body.find("LsmManager")!=std::string::npos);
   CHECK(body.find("Icon=")!=std::string::npos);}
  CHECK((fs::status(path).permissions()&fs::perms::owner_exec)!=fs::perms::none);
  std::string path2; // idempotent: same file updated in place
  CHECK(lsm::runtime::create_manager_desktop_shortcut(path2,err));
  CHECK(path2==path);
  // Foreign file with our name: preserved, numbered name used instead.
  fs::remove(path);
  {std::ofstream(path)<<"foreign, do not touch\n";}
  std::string path3;
  CHECK(lsm::runtime::create_manager_desktop_shortcut(path3,err));
  CHECK(path3!=path);
  {std::ifstream f(path);std::string body;std::getline(f,body);
   CHECK(body=="foreign, do not touch");}
  if(old_home)setenv("HOME",old_home,1);else unsetenv("HOME");
 }
 unsetenv("LSM_VM_NAME");unsetenv("LSM_SSH_PORT");unsetenv("LSM_AGENT_PORT");
 unsetenv("LSM_MANAGER_PORT");unsetenv("LSM_WEBDAV_PORT");
 CHECK(lsm::core::resolve_vm_name()=="lsm-default");
 CHECK(lsm::core::resolve_ssh_port()==2222);
 auto host=lsm::core::probe_host_system(root.string());
 CHECK(host.logical_cpus>0);CHECK(host.total_ram_bytes>0);
 CHECK(lsm::core::host_report_to_json(host).find("\"kvm\"")!=std::string::npos);
 // QMP fake server
 fs::path sock=root/"qmp.sock";
 std::thread server([sock]{
   int fd=socket(AF_UNIX,SOCK_STREAM,0);sockaddr_un a{};a.sun_family=AF_UNIX;strcpy(a.sun_path,sock.string().c_str());
   bind(fd,reinterpret_cast<sockaddr*>(&a),sizeof(a));listen(fd,4);
   for(int conn=0;conn<1;++conn){int c=accept(fd,nullptr,nullptr);if(c<0)break;
     auto send_line=[&](const char*s){send(c,s,strlen(s),0);};
     send_line("{\"QMP\":{\"version\":{}}}\n");char buf[4096];
     for(int i=0;i<2;++i){ssize_t n=recv(c,buf,sizeof(buf)-1,0);if(n<=0)break;buf[n]=0;
       if(strstr(buf,"qmp_capabilities"))send_line("{\"return\":{}}\n");
       else if(strstr(buf,"query-status"))send_line("{\"return\":{\"status\":\"running\"}}\n");
       else send_line("{\"return\":{}}\n");}
     close(c);}
   close(fd);
 });
 std::this_thread::sleep_for(std::chrono::milliseconds(100));
 lsm::core::QmpUnixClient qmp(sock.string());std::string resp;
 CHECK(qmp.execute("{\"execute\":\"query-status\"}",resp));
 CHECK(resp.find("running")!=std::string::npos);
 lsm::core::QmpKeySpec spec{};CHECK(lsm::core::ascii_to_qmp_key('A',spec)&&spec.shift);
 CHECK(lsm::core::build_input_key_event_cmd({{"a",true}}).find("input-send-event")!=std::string::npos);
 server.join();
 // VM argv
 lsm::core::VmManager vm;lsm::core::VmConfig cfg;cfg.qemu_binary="qemu-system-x86_64";
 cfg.system_disk=(root/"disk.qcow2").string();cfg.opencore_disk=(root/"opencore.iso").string();
 {std::ofstream(cfg.system_disk)<<"x";std::ofstream(cfg.opencore_disk)<<"x";}
 auto argv=vm.build_qemu_argv(cfg);std::string joined;for(auto&a:argv)joined+=a+" ";
 CHECK(joined.find("-accel kvm")!=std::string::npos);
 // QEMU window/process title is the LSM name, not the VM name.
 CHECK(joined.find("-name Linux Subsystem for macOS ")!=std::string::npos);
 CHECK(joined.find("reims-graphics-pci")!=std::string::npos);
 CHECK(joined.find("hostfwd=tcp:127.0.0.1:2222-:22")!=std::string::npos);
 CHECK(vm.build_qemu_command(cfg).find("qemu-system-x86_64")!=std::string::npos);
 // Graphics ROM resolution: reims-ctl writes ReimsGraphics-<hash>.rom,
 // so a hard-coded hash goes stale. Newest hashed ROM wins; the
 // unhashed install-time name is the fallback.
 {fs::path rom_root=root/"rom-root";
  fs::path pre=rom_root/"runtime/reims-ctl/prebuilt";
  fs::create_directories(pre);
  CHECK(lsm::core::resolve_reims_rom_path(rom_root.string())==(pre/"ReimsGraphics.rom").string());
  {std::ofstream(pre/"ReimsGraphics.rom")<<"rom";}
  CHECK(lsm::core::resolve_reims_rom_path(rom_root.string())==(pre/"ReimsGraphics.rom").string());
  {std::ofstream(pre/"ReimsGraphics-aaaa.rom")<<"old";}
  {std::ofstream(pre/"ReimsGraphics-bbbb.rom")<<"new";}
  {std::ofstream(pre/"Other-cccc.rom")<<"no";}
  auto now=fs::file_time_type::clock::now();
  fs::last_write_time(pre/"ReimsGraphics-aaaa.rom",now-std::chrono::hours(2));
  fs::last_write_time(pre/"ReimsGraphics-bbbb.rom",now-std::chrono::hours(1));
  CHECK(lsm::core::resolve_reims_rom_path(rom_root.string())==(pre/"ReimsGraphics-bbbb.rom").string());
  lsm::core::VmConfig rc=cfg;
  rc.reims_rom_path=lsm::core::resolve_reims_rom_path(rom_root.string());
  std::string rj;for(auto&a:vm.build_qemu_argv(rc))rj+=a+" ";
  CHECK(rj.find("romfile="+(pre/"ReimsGraphics-bbbb.rom").string())!=std::string::npos);}
 // Window-following resolution: auto (default) + a local QEMU
 // window backend gives way to -display none so the reims device
 // opens its own window (the guest follows its size); a fixed
 // choice keeps the QEMU window, and VNC is never overridden.
 {lsm::core::VmConfig a=cfg;a.headless=false;a.display_backend="gtk";
  std::string aj;for(auto&x:vm.build_qemu_argv(a))aj+=x+" ";
  CHECK(aj.find("-display none")!=std::string::npos);
  CHECK(aj.find("-display gtk")==std::string::npos);
  CHECK(aj.find("resolution=1920x1080")!=std::string::npos);
  lsm::core::VmConfig f=a;f.display_auto_resolution=false;
  std::string fj;for(auto&x:vm.build_qemu_argv(f))fj+=x+" ";
  CHECK(fj.find("-display gtk")!=std::string::npos);
  lsm::core::VmConfig v=a;v.display_backend="vnc";
  std::string vj;for(auto&x:vm.build_qemu_argv(v))vj+=x+" ";
  CHECK(vj.find("-display vnc=127.0.0.1:15")!=std::string::npos);
  lsm::core::VmConfig h=a;h.headless=true;
  std::string hj;for(auto&x:vm.build_qemu_argv(h))hj+=x+" ";
  CHECK(hj.find("-display none")!=std::string::npos);}
 // Legacy hardware profile argv: e1000 + EHCI + std VGA, no virtio/reims.
 {lsm::core::VmConfig legacy=cfg;legacy.nic_model="e1000-82545em";
  legacy.usb_controller="ehci";legacy.enable_reims_vgpu=false;
  std::string lj;for(auto&a:vm.build_qemu_argv(legacy))lj+=a+" ";
  CHECK(lj.find("e1000-82545em,netdev=net0")!=std::string::npos);
  CHECK(lj.find("ich9-usb-ehci1,id=ehci")!=std::string::npos);
  CHECK(lj.find("usb-kbd,bus=ehci.0")!=std::string::npos);
  CHECK(lj.find("VGA,vgamem_mb=64")!=std::string::npos);
  CHECK(lj.find("virtio-net-pci")==std::string::npos);
  CHECK(lj.find("reims-graphics-pci")==std::string::npos);
  CHECK(lj.find("qemu-xhci")==std::string::npos);}
 // App registry with synthetic .app + Mach-O
 fs::path app=root/"Demo.app";fs::create_directories(app/"Contents"/"MacOS");fs::create_directories(app/"Contents"/"Resources");
 {std::ofstream f(app/"Contents"/"Info.plist");f<<"<plist><dict><key>CFBundleIdentifier</key><string>com.example.Demo</string>"
  <<"<key>CFBundleName</key><string>Demo</string><key>CFBundleExecutable</key><string>Demo</string>"
  <<"<key>CFBundleShortVersionString</key><string>1.2</string>"
  <<"<key>CFBundleIconFile</key><string>DemoIcon</string></dict></plist>";}
 { // Minimal .icns carrying one PNG chunk (ic08).
   const unsigned char png[]={0x89,'P','N','G',0x0D,0x0A,0x1A,0x0A,0,0,0,0};
   std::ofstream f(app/"Contents"/"Resources"/"DemoIcon.icns",std::ios::binary);
   auto be32=[&](uint32_t v){unsigned char b[4]={(unsigned char)(v>>24),(unsigned char)(v>>16),(unsigned char)(v>>8),(unsigned char)v};f.write((char*)b,4);};
   f.write("icns",4);be32(8+8+sizeof(png));f.write("ic08",4);be32(8+sizeof(png));
   f.write((const char*)png,sizeof(png));}
 {std::ofstream f(app/"Contents"/"MacOS"/"Demo",std::ios::binary);uint32_t magic=0xFEEDFACF,cpu=0x01000007;f.write((char*)&magic,4);f.write((char*)&cpu,4);}
 lsm::runtime::AppRegistry reg((root/"apps.json").string());lsm::runtime::AppBundleInfo info;std::string err;
 CHECK(reg.register_app(app.string(),info,err));
 CHECK(info.id=="com.example.Demo");CHECK(info.arch==lsm::runtime::BinaryArch::X86_64);
 CHECK(info.version=="1.2");CHECK(info.icon_source=="CFBundleIconFile");
 CHECK(info.icon_path.find("DemoIcon.icns")!=std::string::npos);
 {auto png_out=(root/"demo-icon.png").string();
  CHECK(lsm::runtime::convert_icns_to_ico(info.icon_path,png_out));
  std::ifstream pf(png_out,std::ios::binary);unsigned char magic[4]{};pf.read((char*)magic,4);
  CHECK(magic[0]==0x89&&magic[1]=='P'&&magic[2]=='N'&&magic[3]=='G');}
 lsm::runtime::AppRegistry reg2((root/"apps.json").string());CHECK(reg2.load());CHECK(reg2.list().size()==1);
 CHECK(reg2.list()[0].icon_path==info.icon_path);
 CHECK(reg2.to_json().find("\"has_icon\": true")!=std::string::npos);
 // Shared folder safety
 lsm::services::SharedFolderManager shares;std::string out;
 CHECK(shares.add_mapping({"home",root.string(),"/Volumes/Linux",false},err));
 CHECK(shares.resolve_safe_host_path("home","apps.json",out));
 CHECK(!shares.resolve_safe_host_path("home","../etc/passwd",out));
 // Updater version compare
 CHECK(lsm::runtime::compare_versions("v0.10.0","0.2.5")>0);
 CHECK(lsm::runtime::compare_versions("0.2.5","0.2.5")==0);
 // WebDAV token + PROPFIND
 lsm::runtime::WebDavServer dav(17499,"testtoken123456");
 CHECK(dav.start(err));
 auto dav_resp=http_get(17499,"/testtoken123456/");
 CHECK(dav_resp.find("207")!=std::string::npos);
 CHECK(dav_resp.find("home")!=std::string::npos);
 auto bad=http_get(17499,"/wrong/");
 CHECK(bad.find("403")!=std::string::npos);
 dav.stop();

 // SMBIOS generation / validation / config.plist apply
 {
   using namespace lsm::runtime;
   SmbiosIdentity a,b;std::string e;
   CHECK(smbios_generate("iMac20,1",42,a,e));
   CHECK(smbios_generate("iMac20,1",42,b,e));
   CHECK(a.system_serial_number==b.system_serial_number);
   CHECK(a.system_serial_number.size()==12);
   CHECK(a.mlb.size()==17);CHECK(a.system_uuid.size()==36);CHECK(a.rom.size()==12);
   CHECK(!smbios_generate("Nope1,1",1,b,e));
   SmbiosIdentity bad=a;bad.rom="XYZ";CHECK(!smbios_validate(bad,e));
   bad=a;bad.system_uuid="not-a-uuid";CHECK(!smbios_validate(bad,e));
   fs::path cfgp=root/"config.plist";
   {std::ofstream f(cfgp);f<<"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<plist version=\"1.0\">\n<dict>\n"
     "\t<key>PlatformInfo</key>\n\t<dict>\n\t\t<key>Generic</key>\n\t\t<dict>\n"
     "\t\t\t<key>SystemProductName</key>\n\t\t\t<string>iMac19,1</string>\n"
     "\t\t\t<key>ROM</key>\n\t\t\t<data>AAECAwQFBg==</data>\n"
     "\t\t</dict>\n\t</dict>\n</dict>\n</plist>\n";}
   SmbiosIdentity cur;CHECK(smbios_read_config(cfgp.string(),cur,e));
   CHECK(cur.system_product_name=="iMac19,1");CHECK(cur.rom=="00010203040506"||cur.rom.size()==12);
   std::string backup;
   CHECK(smbios_apply_config(cfgp.string(),a,backup,e));
   CHECK(fs::exists(backup));
   SmbiosIdentity back;CHECK(smbios_read_config(cfgp.string(),back,e));
   CHECK(back.system_product_name==a.system_product_name);
   CHECK(back.system_serial_number==a.system_serial_number);
   CHECK(back.mlb==a.mlb);CHECK(back.system_uuid==a.system_uuid);
   CHECK(back.rom==a.rom);CHECK(back.board_product==a.board_product);
   // Partial free-form edit keeps other fields.
   SmbiosIdentity partial;partial.system_serial_number="C02ABC123PN5";
   partial.rom="02:11:22:33:44:55";
   CHECK(smbios_apply_config(cfgp.string(),partial,backup,e));
   CHECK(smbios_read_config(cfgp.string(),back,e));
   CHECK(back.system_serial_number=="C02ABC123PN5");
   CHECK(back.rom=="021122334455");CHECK(back.mlb==a.mlb);
 }

 // csr-active-config edit + TCC auto-grant ordering + stale windows
 {
   using namespace lsm::runtime;
   std::string e,backup;uint32_t csr=99;bool present=true;
   fs::path cfgp=root/"csr-config.plist";
   {std::ofstream f(cfgp);f<<"<?xml version=\"1.0\"?>\n<plist version=\"1.0\">\n<dict>\n"
     "\t<key>PlatformInfo</key>\n\t<dict>\n\t\t<key>Generic</key>\n\t\t<dict>\n"
     "\t\t\t<key>SystemProductName</key>\n\t\t\t<string>iMac20,1</string>\n"
     "\t\t</dict>\n\t</dict>\n</dict>\n</plist>\n";}
   CHECK(opencore_config_read_csr(cfgp.string(),csr,present,e));
   CHECK(!present&&csr==0);
   CHECK(opencore_config_set_csr(cfgp.string(),0x02,backup,e));
   CHECK(fs::exists(backup));
   CHECK(opencore_config_read_csr(cfgp.string(),csr,present,e));
   CHECK(present&&csr==0x02);
   {std::ifstream f(cfgp);std::string xml((std::istreambuf_iterator<char>(f)),
        std::istreambuf_iterator<char>());
    // Delete entry enforces the Add value; SMBIOS untouched.
    CHECK(xml.find("<string>csr-active-config</string>")!=std::string::npos);
    CHECK(xml.find("iMac20,1")!=std::string::npos);}
   CHECK(opencore_config_set_csr(cfgp.string(),0,backup,e));
   CHECK(opencore_config_read_csr(cfgp.string(),csr,present,e));
   CHECK(present&&csr==0);
   // Misc>Boot picker toggle (offline-repair Recovery entry): defaults
   // when absent, exact bool/integer types, restore round-trip.
   {bool show=true;int timeout=0;
    CHECK(opencore_config_read_picker(cfgp.string(),show,timeout,e));
    CHECK(!show&&timeout==5);
    CHECK(opencore_config_set_picker(cfgp.string(),true,30,backup,e));
    CHECK(opencore_config_read_picker(cfgp.string(),show,timeout,e));
    CHECK(show&&timeout==30);
    CHECK(opencore_config_set_picker(cfgp.string(),false,5,backup,e));
    CHECK(opencore_config_read_picker(cfgp.string(),show,timeout,e));
    CHECK(!show&&timeout==5);
    std::ifstream f(cfgp);std::string xml((std::istreambuf_iterator<char>(f)),
         std::istreambuf_iterator<char>());
    CHECK(xml.find("<key>ShowPicker</key>")!=std::string::npos);
    CHECK(xml.find("iMac20,1")!=std::string::npos);}
   // Repair-temporary picker state: true/0 never auto-boots, the
   // persisted original survives an interrupted repair, and the
   // normal-start guard is a no-op without an OpenCore image.
   {CHECK(opencore_picker_is_temporary(true,0));
    CHECK(!opencore_picker_is_temporary(false,5));
    CHECK(!opencore_picker_is_temporary(true,5));
    std::string state=opencore_picker_state_path(root.string(),"Tahoe");
    bool s=true;int t=0;
    CHECK(!opencore_picker_state_load(state,s,t));
    CHECK(opencore_picker_state_save(state,false,5,e));
    CHECK(opencore_picker_state_load(state,s,t));
    CHECK(!s&&t==5);
    CHECK(opencore_picker_state_save(state,true,10,e));
    CHECK(opencore_picker_state_load(state,s,t));
    CHECK(s&&t==10);
    opencore_picker_state_clear(state);
    CHECK(!opencore_picker_state_load(state,s,t));
    std::string detail;
    CHECK(opencore_ensure_autoboot(root.string(),"NoSuchVm",detail,e));
    CHECK(detail.empty());}
   // OpenCore picker centroid (shared by Recovery entry selection and
   // the post-repair restart wait): leftmost macOS selection sits at
   // cx<0.46, Recovery one step right at cx>=0.46; a lit desktop and
   // a plain black screen are not the picker.
   {auto picker_img=[](int sel_x){int w=1920,h=1080;
      std::vector<uint8_t> px(static_cast<size_t>(w)*h*3,0);
      for(int y=420;y<660;++y)for(int x=sel_x;x<sel_x+240;++x){
        uint8_t* pp=&px[(static_cast<size_t>(y)*w+x)*3];
        pp[0]=pp[1]=pp[2]=120;}
      return px;};
    double cx=0;
    CHECK(picker_selection_centroid_from_pixels(picker_img(686),1920,1080,cx)&&cx<0.46);
    CHECK(picker_selection_centroid_from_pixels(picker_img(840),1920,1080,cx)&&cx>=0.46);
    std::vector<uint8_t> lit(static_cast<size_t>(1920)*1080*3,200);
    CHECK(!picker_selection_centroid_from_pixels(lit,1920,1080,cx));
    std::vector<uint8_t> black(static_cast<size_t>(1920)*1080*3,0);
    CHECK(!picker_selection_centroid_from_pixels(black,1920,1080,cx));}
   // Existing NVRAM without Delete: entry is added exactly once.
   {std::ofstream f(cfgp);f<<"<?xml version=\"1.0\"?>\n<plist version=\"1.0\">\n<dict>\n"
     "\t<key>NVRAM</key>\n\t<dict>\n\t\t<key>Add</key>\n\t\t<dict>\n"
     "\t\t\t<key>7C436110-AB2A-4BBB-A880-FE41995C9F82</key>\n\t\t\t<dict>\n"
     "\t\t\t\t<key>csr-active-config</key>\n\t\t\t\t<data>AAAAAA==</data>\n"
     "\t\t\t</dict>\n\t\t</dict>\n\t</dict>\n</dict>\n</plist>\n";}
   CHECK(opencore_config_set_csr(cfgp.string(),0x02,backup,e));
   CHECK(opencore_config_set_csr(cfgp.string(),0x02,backup,e));
   {std::ifstream f(cfgp);std::string xml((std::istreambuf_iterator<char>(f)),
        std::istreambuf_iterator<char>());
    size_t first=xml.find("<string>csr-active-config</string>");
    CHECK(first!=std::string::npos);
    CHECK(xml.find("<string>csr-active-config</string>",first+1)==std::string::npos);}
   // Fast path: already granted in the current boot, no csr cycle.
   TccGrantHooks hooks;
   hooks.ssh=[](const std::string&,std::string& out){
     out="screen_recording_grant=granted";return 0;};
   auto granted=tcc_auto_grant((root/"missing.qcow2").string(),hooks,1);
   CHECK(granted.status==TccGrantStatus::Granted);
   CHECK(granted.csr_restored);
   // Denied + unreadable OpenCore: needs_user fallback, csr untouched.
   hooks.ssh=[](const std::string&,std::string& out){
     out="screen_recording_grant=needs_user reason=tcc-write-denied";return 3;};
   auto denied=tcc_auto_grant((root/"missing.qcow2").string(),hooks,1);
   CHECK(denied.status==TccGrantStatus::NeedsUser);
   CHECK(denied.csr_restored);
   CHECK(denied.detail.find("Privacy")!=std::string::npos);
   // Stale windows from a previous boot are dropped on clear.
   lsm::compositor::RootlessCompositor comp;
   lsm::proto::WindowDescriptor d{};d.window_id=42;d.pid=7;
   d.bounds.width=200;d.bounds.height=100;d.visible=1;
   CHECK(comp.create_or_update_window(d,"Stale"));
   CHECK(comp.list_windows().size()==1);
   comp.clear_windows();
   CHECK(comp.list_windows().empty());
   // Desktop mode hides rootless windows without dropping them:
   // tracked while hidden, no host window, visible again on return.
   CHECK(comp.create_or_update_window(d,"DesktopHidden"));
   std::vector<uint8_t> px(200*100*4,0x40);
   CHECK(comp.present_bgra_frame(42,200,100,200*4,px.data()));
   uint64_t presented_before=comp.presented_total();
   comp.set_windows_visible(false);
   CHECK(!comp.windows_visible());
   CHECK(comp.list_windows().size()==1);
   CHECK(!comp.list_windows()[0].visible);
   // New guest windows are tracked, not shown, while hidden.
   lsm::proto::WindowDescriptor d2=d;d2.window_id=43;
   CHECK(comp.create_or_update_window(d2,"NewWhileHidden"));
   CHECK(comp.list_windows().size()==2);
   CHECK(!comp.list_windows()[0].visible&&!comp.list_windows()[1].visible);
   // Frames update the retained image but present nothing.
   CHECK(comp.present_bgra_frame(42,200,100,200*4,px.data()));
   CHECK(comp.presented_total()==presented_before);
   CHECK(!comp.inject_input_for_test(42,"click",10,10,0));
   comp.refresh_windows(); // must not resurrect host windows
   CHECK(!comp.list_windows()[0].visible);
   comp.set_windows_visible(true);
   CHECK(comp.windows_visible());
   CHECK(comp.list_windows().size()==2);
   CHECK(comp.list_windows()[0].visible&&comp.list_windows()[1].visible);
   comp.clear_windows();
   // Host IME toggle keys (private VKs from evdev/keysym mapping) must
   // reach the guest as eisu/kana, not the invalid 0xFF keycode.
   CHECK(lsm::compositor::vk_to_mac_keycode(0xf0)==0x66); // eisu
   CHECK(lsm::compositor::vk_to_mac_keycode(0xf1)==0x68); // kana
   CHECK(lsm::compositor::vk_to_mac_keycode(0)==0xFF);    // unmapped sentinel
   // Numpad VKs (evdev KP keys) map to macOS numpad keycodes instead
   // of being dropped as unmapped physical keys.
   CHECK(lsm::compositor::vk_to_mac_keycode(0x60)==0x52); // KP0
   CHECK(lsm::compositor::vk_to_mac_keycode(0x68)==0x5B); // KP8
   CHECK(lsm::compositor::vk_to_mac_keycode(0x6b)==0x45); // KP+
   CHECK(lsm::compositor::vk_to_mac_keycode(0x6e)==0x41); // KP.
   // Physical-input diagnostics start empty; synthetic input-test
   // events must not masquerade as physical seat events.
   auto phys=comp.physical_input_stats();
   CHECK(phys.wl_pointer_button==0&&phys.wl_keyboard_key==0);
   CHECK(phys.wl_button_forwarded==0&&phys.wl_key_forwarded==0);
   CHECK(phys.x11_button==0&&phys.x11_key==0);
   CHECK(phys.last_unix_ms==0&&phys.last_kind.empty());
   CHECK(phys.wl_pointer_window==0&&phys.wl_keyboard_window==0);
   CHECK(!phys.ime_preedit_active);
 }

 // Disk image inspect/import (source never modified)
 {
   using namespace lsm::runtime;
   std::string e;
   // Fake qemu-img: info fails (header detection path), convert copies,
   // FAKE_QEMU_FAIL=1 makes convert fail after creating a partial output.
   fs::path fakebin=root/"fakebin";fs::create_directories(fakebin);
   {std::ofstream f(fakebin/"qemu-img");
    f<<"#!/bin/sh\n"
       "if [ \"$1\" = info ]; then exit 1; fi\n"
       "if [ \"$1\" = convert ]; then\n"
       "  for last; do :; done\n"
       "  if [ \"${FAKE_QEMU_FAIL:-0}\" = 1 ]; then echo partial > \"$last\"; exit 1; fi\n"
       "  cp \"$4\" \"$last\"; exit 0; fi\n"
       "exit 1\n";}
   fs::permissions(fakebin/"qemu-img",fs::perms::owner_all);
   std::string saved_path=std::getenv("PATH")?std::getenv("PATH"):"";
   setenv("PATH",(fakebin.string()+":"+saved_path).c_str(),1);
   auto no_import_temps=[&](const fs::path& dir){
     std::error_code ec2;
     for(auto&en:fs::directory_iterator(dir,ec2))
       if(en.path().filename().string().rfind(".lsm-import-",0)==0)return false;
     return true;};
   // Bare APFS partition image.
   fs::path part=root/"part.img";
   {std::ofstream f(part,std::ios::binary);std::vector<char> b(4*1024*1024,0);
    std::memcpy(b.data()+32,"NXSB",4);f.write(b.data(),b.size());}
   DiskImageInfo info;
   CHECK(disk_inspect(part.string(),info,e));
   CHECK(info.format=="raw");CHECK(info.filesystem=="APFS");
   CHECK(info.classification=="partition-image");
   // Wrap into GPT + convert (needs qemu-img).
   DiskImportResult res;
   if(disk_import(part.string(),(root/"imported").string(),"macos-part",
                  DiskImportMode::Auto,res,e)){
     CHECK(res.mode_used=="wrap-gpt");
     CHECK(fs::exists(res.output_path));
     DiskImageInfo wrapped;
     CHECK(disk_inspect((root/"imported"/"macos-part-wrapped.raw").string(),
                        wrapped,e));
     CHECK(wrapped.has_gpt);CHECK(wrapped.partitions.size()==2);
     CHECK(wrapped.partitions[1].name=="macOS");
     // Source untouched: still a bare partition image.
     CHECK(disk_inspect(part.string(),info,e));
     CHECK(info.classification=="partition-image");
     // Refuses overwrite.
     DiskImportResult again;
     CHECK(!disk_import(part.string(),(root/"imported").string(),
                        "macos-part",DiskImportMode::Auto,again,e));
   } else {
     std::cerr<<"disk import skipped: "<<e<<"\n";
   }
   // VMDK magic detection (no qemu-img needed for the header check path
   // when qemu-img rejects the synthetic file).
   fs::path vmdk=root/"fake.vmdk";
   {std::ofstream f(vmdk,std::ios::binary);std::vector<char> b(4096,0);
    std::memcpy(b.data(),"KDMV",4);f.write(b.data(),b.size());}
   CHECK(disk_inspect(vmdk.string(),info,e));
   CHECK(info.format=="vmdk"||info.format=="raw");

   // Free-space pre-flight.
   CHECK(disk_check_free_space(root.string(),1,e));
   CHECK(!disk_check_free_space(root.string(),UINT64_MAX/2,e));
   CHECK(e.find("not enough free space")!=std::string::npos);

   // Output conflict is detected before any work: no wrapped sibling,
   // no temporaries.
   {
     fs::path dest=root/"imported-conflict";fs::create_directories(dest);
     {std::ofstream(dest/"macos-part.qcow2")<<"existing";}
     DiskImportResult r;
     CHECK(!disk_import(part.string(),dest.string(),"macos-part",
                        DiskImportMode::Auto,r,e));
     CHECK(e.find("already exists")!=std::string::npos);
     CHECK(!fs::exists(dest/"macos-part-wrapped.raw"));
     CHECK(no_import_temps(dest));
   }
   // Convert failure: nothing published, partial temporaries removed.
   {
     fs::path dest=root/"imported-fail";
     setenv("FAKE_QEMU_FAIL","1",1);
     DiskImportResult r;
     CHECK(!disk_import(part.string(),dest.string(),"macos-part",
                        DiskImportMode::Auto,r,e));
     unsetenv("FAKE_QEMU_FAIL");
     CHECK(!fs::exists(dest/"macos-part.qcow2"));
     CHECK(!fs::exists(dest/"macos-part-wrapped.raw"));
     CHECK(no_import_temps(dest));
   }
   // gzip raw APFS partition (.img.gz): magic detection, streaming
   // decompression, exact size confirmation, source unchanged.
   if(std::system("command -v gzip >/dev/null 2>&1")==0){
     fs::path raw=root/"apfs-part.img";
     {std::ofstream f(raw,std::ios::binary);
      std::vector<char> b(2*1024*1024,0);
      std::memcpy(b.data()+32,"NXSB",4);
      for(size_t i=4096;i<b.size();i+=65536)b[i]=static_cast<char>(i>>8);
      f.write(b.data(),b.size());}
     fs::path gz=root/"apfs-part.img.gz";
     std::string cmd="gzip -c '"+raw.string()+"' > '"+gz.string()+"'";
     CHECK(std::system(cmd.c_str())==0);
     uint64_t gz_size=fs::file_size(gz);
     CHECK(disk_inspect(gz.string(),info,e));
     CHECK(info.gzip_compressed);CHECK(info.format=="raw");
     CHECK(info.filesystem=="APFS");
     CHECK(info.classification=="partition-image");
     CHECK(disk_info_json(info).find("\"gzip_compressed\":true")!=std::string::npos);
     fs::path dest=root/"imported-gz";
     DiskImportResult r;
     CHECK(disk_import(gz.string(),dest.string(),"apfs-gz",
                       DiskImportMode::Auto,r,e));
     CHECK(r.mode_used=="wrap-gpt");
     CHECK(fs::exists(r.output_path));CHECK(fs::exists(r.wrapped_path));
     CHECK(r.info.uncompressed_bytes==2ull*1024*1024);
     CHECK(r.info.virtual_bytes==2ull*1024*1024);
     CHECK(fs::file_size(gz)==gz_size);  // source unchanged
     CHECK(no_import_temps(dest));
     DiskImageInfo wrapped;
     CHECK(disk_inspect(r.wrapped_path,wrapped,e));
     CHECK(wrapped.has_gpt);CHECK(wrapped.partitions.size()==2);
     // Truncated gzip: import fails and leaves no outputs/temporaries.
     fs::path bad=root/"apfs-bad.img.gz";
     {std::ifstream in(gz,std::ios::binary);std::ofstream out(bad,std::ios::binary);
      std::vector<char> b(1024);in.read(b.data(),b.size());
      out.write(b.data(),in.gcount());}
     fs::path dest2=root/"imported-gz-bad";
     DiskImportResult r2;
     CHECK(!disk_import(bad.string(),dest2.string(),"apfs-bad",
                        DiskImportMode::Auto,r2,e));
     CHECK(!fs::exists(dest2/"apfs-bad.qcow2"));
     CHECK(!fs::exists(dest2/"apfs-bad-wrapped.raw"));
     CHECK(no_import_temps(dest2));
   }
   // .gz suffix without gzip magic is rejected, not treated as raw.
   {
     fs::path fake=root/"not-gzip.img.gz";
     {std::ofstream f(fake,std::ios::binary);std::vector<char> b(4096,0);
      std::memcpy(b.data()+32,"NXSB",4);f.write(b.data(),b.size());}
     CHECK(!disk_inspect(fake.string(),info,e));
     CHECK(e.find("no gzip magic")!=std::string::npos);
   }
   setenv("PATH",saved_path.c_str(),1);
 }


 // LSM VM folder / LSM root import (source never modified)
 {
   using namespace lsm::runtime;
   std::string e;
   auto write_qcow2=[&](const fs::path& path){
     std::ofstream f(path,std::ios::binary);
     std::vector<char> b(1024*1024,0);
     std::memcpy(b.data(),"QFI\xfb",4);
     b[7]=3; // version 3
     uint64_t vs=8ull<<30;
     for(int i=0;i<8;++i)b[24+i]=static_cast<char>(vs>>(56-8*i));
     f.write(b.data(),b.size());
   };
   auto make_vm=[&](const fs::path& dir,const std::string& name,bool external_disk){
     fs::create_directories(dir);
     fs::path disk=external_disk?dir.parent_path()/(name+"-external.qcow2"):dir/"disk.qcow2";
     write_qcow2(disk);write_qcow2(dir/"opencore.qcow2");
     {std::ofstream(dir/"OVMF_CODE.fd")<<"code";}
     {std::ofstream(dir/"OVMF_VARS.fd")<<"vars";}
     {std::ofstream(dir/"lsm-settings.conf")<<"display_mode=desktop\n";}
     {std::ofstream(dir/"vm.toml")
       <<"name = \""<<name<<"\"\nprofile = \"q35-x86_64\"\ncpus = 4\nmemory_mib = 8192\n"
       <<"disk = \""<<disk.string()<<"\"\ndisk_format = \"qcow2\"\n"
       <<"[network]\nssh_port = 12229\n[q35]\nopencore = \"opencore.qcow2\"\n"
       <<"firmware_code = \"OVMF_CODE.fd\"\nfirmware_vars = \"OVMF_VARS.fd\"\n"
       <<"installer = \"/old/root/agent/lsm-guest-agent.iso\"\n";}
     return disk;
   };
   fs::path src_root=root/"old-lsm";
   fs::path vm1=src_root/"runtime"/"reims-ctl"/"vms"/"alpha";
   fs::path ext_disk=make_vm(vm1,"alpha",true);
   make_vm(src_root/"runtime"/"reims-ctl"/"vms"/"beta","beta",false);
   // Runtime components live in the source LSM root, not the VM folder.
   fs::create_directories(src_root/"cache/cargo/bin");
   fs::create_directories(src_root/"runtime/reims-ctl/qemu/current/bin");
   fs::create_directories(src_root/"runtime/reims-ctl/prebuilt");
   fs::create_directories(src_root/"runtime/reims-ctl/ambrosia");
   {std::ofstream(src_root/"cache/cargo/bin/reims-ctl")<<"reims";}
   {std::ofstream(src_root/"cache/cargo/bin/reims-util")<<"util";}
   {std::ofstream(src_root/"runtime/reims-ctl/qemu/current/bin/qemu-system-x86_64")<<"qemu";}
   {std::ofstream(src_root/"runtime/reims-ctl/prebuilt/ReimsGraphics.rom")<<"rom";}
   {std::ofstream(src_root/"runtime/reims-ctl/ambrosia/ambrosia-0.1.3.bin")<<"amb";}
   {std::ofstream(src_root/"runtime/reims-ctl/install.toml")<<"x";}
   fs::permissions(src_root/"cache/cargo/bin/reims-ctl",fs::perms::owner_all);
   fs::permissions(src_root/"runtime/reims-ctl/qemu/current/bin/qemu-system-x86_64",fs::perms::owner_all);
   // A fresh install has no GPU ROM on disk: reims-ctl embeds it and only
   // writes it out when it first starts a VM, so it is not a required asset.
   fs::remove(src_root/"runtime/reims-ctl/prebuilt/ReimsGraphics.rom");
   CHECK(missing_reims_runtime_assets(src_root.string()).empty());
   {std::ofstream(src_root/"runtime/reims-ctl/prebuilt/ReimsGraphics.rom")<<"rom";}
   uint64_t ext_size=fs::file_size(ext_disk);
   std::vector<VmImportCandidate> cands;
   CHECK(vm_import_inspect(src_root.string(),cands,e));
   CHECK(cands.size()==2);
   CHECK(cands[0].name=="alpha");CHECK(cands[0].cpus==4);
   CHECK(cands[0].memory_mib==8192);CHECK(cands[0].display_mode=="desktop");
   CHECK(cands[0].agent_iso_mounted);CHECK(cands[0].error.empty());
   CHECK(cands[0].source_root==src_root.string());
   CHECK(!cands[0].warnings.empty()); // external disk reference reported
   CHECK(vm_import_candidates_json(cands).find("\"alpha\"")!=std::string::npos);
   // Single VM folder inspect.
   std::vector<VmImportCandidate> one;
   CHECK(vm_import_inspect(vm1.string(),one,e));CHECK(one.size()==1);
   // Import alpha under a new name into a fresh root.
   fs::path dest_root=root/"new-lsm";
   VmImportOptions opt;opt.dest_name="alpha-copy";opt.ssh_port=2222;
   VmImportResult res;
   CHECK(vm_import_copy(cands[0],dest_root.string(),opt,res,e));
   fs::path dest=dest_root/"runtime"/"reims-ctl"/"vms"/"alpha-copy";
   CHECK(res.dest_dir==dest.string());
   CHECK(fs::exists(dest/"disk.qcow2"));CHECK(fs::exists(dest/"opencore.qcow2"));
   CHECK(fs::exists(dest/"OVMF_CODE.fd"));CHECK(fs::exists(dest/"OVMF_VARS.fd"));
   CHECK(fs::exists(dest/"lsm-vm.json"));
   {std::ifstream f(dest/"lsm-vm.json");std::string meta((std::istreambuf_iterator<char>(f)),std::istreambuf_iterator<char>());
    CHECK(meta.find(src_root.string())!=std::string::npos);}
   CHECK(missing_reims_runtime_assets(dest_root.string()).empty());
   // Importing from an LSM root carries the runtime assets over, so the
   // imported VM can actually start in the destination root.
   CHECK(fs::is_symlink(dest_root/"cache/cargo/bin/reims-ctl"));
   CHECK(fs::is_symlink(dest_root/"runtime/reims-ctl/qemu"));
   CHECK(fs::is_symlink(dest_root/"runtime/reims-ctl/prebuilt"));
   CHECK(fs::exists(dest_root/"runtime/reims-ctl/qemu/current/bin/qemu-system-x86_64"));
   {std::ifstream f(dest/"vm.toml");std::string toml((std::istreambuf_iterator<char>(f)),std::istreambuf_iterator<char>());
    CHECK(toml.find("name = \"alpha-copy\"")!=std::string::npos);
    CHECK(toml.find((dest/"disk.qcow2").string())!=std::string::npos);
    CHECK(toml.find(ext_disk.string())==std::string::npos);
    CHECK(toml.find("ssh_port = 2222")!=std::string::npos);
    CHECK(toml.find("installer") == std::string::npos);}
   {std::ifstream f(dest/"lsm-settings.conf");std::string v((std::istreambuf_iterator<char>(f)),std::istreambuf_iterator<char>());
    CHECK(v.find("display_mode=desktop")!=std::string::npos);}
   // Source untouched; name conflict refused without modification.
   CHECK(fs::file_size(ext_disk)==ext_size);
   VmImportResult again;
   CHECK(!vm_import_copy(cands[0],dest_root.string(),opt,again,e));
   CHECK(e.find("already exists")!=std::string::npos);
   // Broken VM (missing firmware) is reported, not imported.
   fs::path broken=root/"broken-vm";make_vm(broken,"broken",false);
   fs::remove(broken/"OVMF_VARS.fd");
   std::vector<VmImportCandidate> bc;
   CHECK(vm_import_inspect(broken.string(),bc,e));
   CHECK(bc.size()==1);CHECK(!bc[0].error.empty());
   VmImportOptions bopt;bopt.dest_name="broken-copy";
   VmImportResult bres;
   CHECK(!vm_import_copy(bc[0],dest_root.string(),bopt,bres,e));
   CHECK(!fs::exists(dest_root/"runtime"/"reims-ctl"/"vms"/"broken-copy"));
   // Moved/renamed LSM root: vm.toml still records the system disk under
   // the old absolute root; inspect must rebase it onto the new root.
   {
     fs::path old_root=root/"moved-old";
     fs::path vm=old_root/"runtime"/"reims-ctl"/"vms"/"gamma";
     fs::path sibling=old_root/"runtime"/"reims-ctl"/"vms"/"gamma-disk";
     fs::create_directories(sibling);
     fs::path disk=sibling/"imported.qcow2";write_qcow2(disk);
     make_vm(vm,"gamma",false);
     {std::ofstream(vm/"vm.toml",std::ios::app)
       <<"disk = \""<<disk.string()<<"\"\n";}
     fs::path new_root=root/"moved-new";
     fs::rename(old_root,new_root);
     std::vector<VmImportCandidate> moved;
     CHECK(vm_import_inspect(new_root.string(),moved,e));
     CHECK(moved.size()==1);CHECK(moved[0].error.empty());
     CHECK(moved[0].disk_path==(new_root/"runtime"/"reims-ctl"/"vms"/"gamma-disk"/"imported.qcow2").string());
   }
   // Import intermediates / unreferenced disk images are not copied,
   // and the estimate uses allocated (sparse) size, not apparent size.
   {
     fs::path vm=root/"delta-vm";make_vm(vm,"delta",false);
     fs::create_directories(vm/"imported");
     {std::ofstream f(vm/"imported"/"wrapped.raw",std::ios::binary);}
     fs::resize_file(vm/"imported"/"wrapped.raw",300ull<<20);
     write_qcow2(vm/"extra.qcow2");
     std::vector<VmImportCandidate> dc;
     CHECK(vm_import_inspect(vm.string(),dc,e));
     CHECK(dc.size()==1);CHECK(dc[0].error.empty());
     CHECK(dc[0].excluded_files>=2);
     CHECK(dc[0].excluded_bytes>=(300ull<<20));
     CHECK(dc[0].total_bytes<(100ull<<20));
     VmImportOptions dopt;dopt.dest_name="delta-copy";
     VmImportResult dres;
     CHECK(vm_import_copy(dc[0],dest_root.string(),dopt,dres,e));
     fs::path ddest=dest_root/"runtime"/"reims-ctl"/"vms"/"delta-copy";
     CHECK(fs::exists(ddest/"disk.qcow2"));
     CHECK(!fs::exists(ddest/"imported"));
     CHECK(!fs::exists(ddest/"extra.qcow2"));
     CHECK(fs::file_size(ddest/"disk.qcow2")==fs::file_size(vm/"disk.qcow2"));
   }
   // Not a VM at all.
   std::vector<VmImportCandidate> none;
   fs::create_directories(root/"empty-dir");
   CHECK(!vm_import_inspect((root/"empty-dir").string(),none,e));

   // Export beta with runtime, then import the export back.
   {
     fs::path export_parent=root/"exports";fs::create_directories(export_parent);
     VmExportInfo einfo;
     CHECK(vm_export_inspect(src_root.string(),"beta",export_parent.string(),true,einfo,e));
     CHECK(einfo.required_bytes>0);CHECK(einfo.free_bytes>=einfo.required_bytes);
     CHECK(einfo.dest_dir==(export_parent/"beta.lsm-vm").string());
     VmExportOptions eopt;VmExportResult eres;
     CHECK(vm_export_copy(src_root.string(),"beta",export_parent.string(),eopt,nullptr,eres,e));
     CHECK(fs::exists(export_parent/"beta.lsm-vm/runtime/reims-ctl/vms/beta/disk.qcow2"));
     CHECK(fs::exists(export_parent/"beta.lsm-vm/cache/cargo/bin/reims-ctl"));
     CHECK(!fs::is_symlink(export_parent/"beta.lsm-vm/cache/cargo/bin/reims-ctl"));
     CHECK(missing_reims_runtime_assets((export_parent/"beta.lsm-vm").string()).empty());
     CHECK(fs::exists(export_parent/"beta.lsm-vm/xdg-config/reims-ctl/vms.toml"));
     // Existing destination refused, source untouched.
     CHECK(!vm_export_copy(src_root.string(),"beta",export_parent.string(),eopt,nullptr,eres,e));
     CHECK(fs::exists(src_root/"runtime/reims-ctl/vms/beta/disk.qcow2"));
     std::vector<VmImportCandidate> ecands;
     CHECK(vm_import_inspect((export_parent/"beta.lsm-vm").string(),ecands,e));
     CHECK(ecands.size()==1);CHECK(ecands[0].error.empty());
     fs::path reimport_root=root/"reimport-lsm";
     VmImportOptions ropt;ropt.dest_name="beta-back";
     VmImportResult rres;
     CHECK(vm_import_copy(ecands[0],reimport_root.string(),ropt,rres,e));
     CHECK(fs::exists(reimport_root/"runtime/reims-ctl/vms/beta-back/disk.qcow2"));
     CHECK(missing_reims_runtime_assets(reimport_root.string()).empty());
   }
   // Broken import destination auto-repair: dangling links and partial
   // directories are completed from another LSM root.
   {
     fs::path broken_root=root/"broken-dest";
     fs::create_directories(broken_root/"cache/cargo/bin");
     fs::create_directories(broken_root/"runtime/reims-ctl/qemu");
     fs::create_directories(broken_root/"runtime/reims-ctl/prebuilt");
     std::error_code ec;
     fs::create_symlink(root/"does-not-exist",broken_root/"cache/cargo/bin/reims-ctl",ec);
     CHECK(!missing_reims_runtime_assets(broken_root.string()).empty());
     RuntimeAssetsStatus status;
     // Stale same-name registry entry (VM moved/re-imported) is repaired.
     fs::create_directories(broken_root/"runtime/reims-ctl/vms/Tahoe");
     {std::ofstream(broken_root/"runtime/reims-ctl/vms/Tahoe/vm.toml")<<"name = \"Tahoe\"\n";}
     fs::create_directories(broken_root/"xdg-config/reims-ctl");
     {std::ofstream reg(broken_root/"xdg-config/reims-ctl/vms.toml");
      reg<<"[[vm]]\nname = \"Tahoe\"\ndir = \"/old/root/runtime/reims-ctl/vms/Tahoe\"\n"
         <<"[[vm]]\nname = \"elsewhere\"\ndir = \"/other/root/runtime/reims-ctl/vms/elsewhere\"\n";}
     CHECK(ensure_reims_runtime_assets(broken_root.string(),src_root.string(),nullptr,status,e));
     CHECK(status.ready);CHECK(status.source_root==src_root.string());
     {std::ifstream reg(broken_root/"xdg-config/reims-ctl/vms.toml");
      std::string text((std::istreambuf_iterator<char>(reg)),
                       std::istreambuf_iterator<char>());
      CHECK(text.find("/old/root")==std::string::npos);
      CHECK(text.find((broken_root/"runtime/reims-ctl/vms/Tahoe").string())!=std::string::npos);
      CHECK(text.find("/other/root/runtime/reims-ctl/vms/elsewhere")!=std::string::npos);}
     CHECK(missing_reims_runtime_assets(broken_root.string()).empty());
     CHECK(fs::exists(broken_root/"runtime/reims-ctl/qemu/current/bin/qemu-system-x86_64"));
   }
   // VM deletion: exact confirmation, only the target folder, symlink
   // targets / external disks / other VMs / shared runtime preserved.
   {
     fs::path other=dest_root/"runtime"/"reims-ctl"/"vms"/"other-vm";
     make_vm(other,"other-vm",false);
     fs::path outside=root/"outside-keep.txt";
     {std::ofstream(outside)<<"keep";}
     std::error_code ec;
     fs::create_symlink(outside,dest/"outside-link",ec);
     CHECK(!ec);
     VmDeleteInfo dinfo;
     CHECK(vm_delete_inspect(dest_root.string(),"alpha-copy",dinfo,e));
     CHECK(dinfo.total_bytes>0);CHECK(!dinfo.running);
     CHECK(!dinfo.warnings.empty());
     CHECK(!vm_delete(dest_root.string(),"alpha-copy","wrong-name",dinfo,e));
     CHECK(fs::exists(dest/"disk.qcow2"));
     CHECK(vm_delete(dest_root.string(),"alpha-copy","alpha-copy",dinfo,e));
     CHECK(!fs::exists(dest));
     CHECK(fs::exists(other/"disk.qcow2"));
     CHECK(fs::exists(outside));
     CHECK(fs::exists(ext_disk));
     CHECK(fs::is_symlink(dest_root/"cache/cargo/bin/reims-ctl"));
     CHECK(fs::exists(dest_root/"runtime/reims-ctl/qemu/current/bin/qemu-system-x86_64"));
     // A VM folder that is itself a symlink is refused, target intact.
     fs::path link_vm=dest_root/"runtime"/"reims-ctl"/"vms"/"linked-vm";
     fs::create_directory_symlink(other,link_vm,ec);
     CHECK(!ec);
     CHECK(!vm_delete_inspect(dest_root.string(),"linked-vm",dinfo,e));
     CHECK(e.find("symlink")!=std::string::npos);
     CHECK(fs::exists(other/"disk.qcow2"));
     CHECK(!vm_delete(dest_root.string(),"../escape","../escape",dinfo,e));
   }
 }

 // Guest session policy host integration (no guest contact, no password path)
 {
   using namespace lsm::runtime;
   CHECK(valid_guest_session_user("alice"));
   CHECK(!valid_guest_session_user("root"));
   CHECK(!valid_guest_session_user("alice;rm"));
   fs::path script=root/"lsm-session-policy.sh";
   {std::ofstream(script)<<"#!/bin/sh\n";}
   setenv("LSM_GUEST_SESSION_SCRIPT",script.string().c_str(),1);
   setenv("LSM_GUEST_SSH_TARGET","alice@127.0.0.1",1);
   auto hs=guest_session_host_status(root.string(),2222);
   CHECK(hs.script_present);CHECK(hs.ssh_target_configured);
   std::string js=guest_session_status_json(hs,false,0,"stopped");
   CHECK(js.find("\"guest_contacted\":false")!=std::string::npos);
   CHECK(js.find("\"password_via_api\":false")!=std::string::npos);
   auto enable=guest_session_ssh_argv(hs,"enable","alice",false,true);
   std::string joined;for(auto&a:enable)joined+=a+" ";
   CHECK(joined.find("ssh -tt")!=std::string::npos);
   CHECK(joined.find("lsm-session-policy.sh enable --user alice")!=std::string::npos);
   CHECK(joined.find("password")==std::string::npos);
   auto scp=guest_session_scp_argv(hs);
   CHECK(scp.size()>=3&&scp[0]=="scp");
   CHECK(scp.back()=="alice@127.0.0.1:.local/share/lsm/lsm-session-policy.sh");
   auto mkdir_argv=guest_session_mkdir_argv(hs);
   std::string mkdir_joined;for(auto&a:mkdir_argv)mkdir_joined+=a+" ";
   CHECK(mkdir_joined.find("mkdir -p ~/.local/share/lsm")!=std::string::npos);
   CHECK(mkdir_joined.find("share/wsm")==std::string::npos);
   CHECK(joined.find("sh ~/.local/share/lsm/lsm-session-policy.sh")!=std::string::npos);
   unsetenv("LSM_GUEST_SESSION_SCRIPT");unsetenv("LSM_GUEST_SSH_TARGET");
 }

 {
   auto apps=lsm::runtime::parse_guest_app_list(
     "com.apple.Safari\tSafari\t26.0\t/Applications/Safari.app\tSafari\t\t1\n"
     "bad;id\tBad\t1\t/Applications/Bad.app\t\t\t0\n"
     "com.example.App\tExample\t2\t/System/Applications/Utilities/Example.app\t\tAppIcon\t1\n"
     "com.apple.Safari\tSafari Duplicate\t26.0\t/System/Applications/Safari.app\t\t\t1\n"
     "com.example.User\tUser App\t3\t/Users/alice/Applications/User App.app\t\t\t0\n");
   CHECK(apps.size()==3);
   CHECK(apps[0].id=="com.apple.Safari");
   CHECK(apps[0].icon_source=="CFBundleIconFile");
   CHECK(apps[1].bundle_path=="/System/Applications/Utilities/Example.app");
   CHECK(apps[1].icon_source=="CFBundleIconName");
   CHECK(apps[2].source=="guest");
   std::string list_cmd=lsm::runtime::guest_app_list_remote_command();
   CHECK(list_cmd.find("find /System/Applications -maxdepth 3")!=std::string::npos);
   CHECK(list_cmd.find("Finder.app")!=std::string::npos);
   // The guest shell is zsh: find grouping parens must reach it
   // backslash-escaped, or zsh glob-errors and only Finder syncs.
   CHECK(list_cmd.find("\\( -type d -o -type l \\)")!=std::string::npos);
   std::string icon_cmd=lsm::runtime::guest_app_icon_archive_remote_command(apps);
   CHECK(icon_cmd.find("NSWorkspace")!=std::string::npos);
   CHECK(icon_cmd.find("com.apple.Safari.png")!=std::string::npos);
   // Guest icon archive installs only validated flat PNG entries.
   {
     auto stage=root/"icon-stage";fs::create_directories(stage);
     const unsigned char png[]={0x89,'P','N','G',0x0D,0x0A,0x1A,0x0A,1,2,3};
     {std::ofstream f(stage/"com.apple.Safari.png",std::ios::binary);f.write((const char*)png,sizeof(png));}
     auto archive=(root/"guest-icons.tgz").string();
     std::string cmd="tar -czf '"+archive+"' -C '"+stage.string()+"' .";
     CHECK(std::system(cmd.c_str())==0);
     auto cache=(root/"icon-cache").string();
     CHECK(lsm::runtime::install_guest_app_icons(archive,cache,apps)==1);
     CHECK(apps[0].icon_path==cache+"/com.apple.Safari.png");
     CHECK(apps[0].icon_source=="guest");
     CHECK(fs::exists(apps[0].icon_path));
     // Existing shortcut gains Icon= on the next sync.
     setenv("XDG_DATA_HOME",(root/"xdg-icons").string().c_str(),1);
     setenv("XDG_DESKTOP_DIR",(root/"no-desktop").string().c_str(),1);
     std::string desktop;
     CHECK(lsm::runtime::create_app_start_menu_shortcut("Safari","com.apple.Safari","",desktop));
     CHECK(lsm::runtime::create_app_start_menu_shortcut("Safari","com.apple.Safari",apps[0].icon_path,desktop));
     std::ifstream df(desktop);std::string body((std::istreambuf_iterator<char>(df)),std::istreambuf_iterator<char>());
     CHECK(body.find("Icon="+apps[0].icon_path)!=std::string::npos);
   }
   lsm::runtime::SmbiosIdentity id;std::string e;
   CHECK(lsm::runtime::smbios_generate("iMac20,1",7,id,e));
   std::string red=lsm::runtime::smbios_redacted_json(id);
   CHECK(red.find(id.system_serial_number)==std::string::npos);
   CHECK(red.find(id.mlb)==std::string::npos);
   CHECK(red.find("identifiers_redacted")!=std::string::npos);
 }

 // Existing configured VM recognised on first launch: the daemon
 // constructs the provisioner with the default VM name, then re-points
 // it at the configured VM (set_vm_name). That must recompute the
 // snapshot, or a reinstall's first Manager launch shows the setup
 // wizard for a VM that already exists (user report 2026-12-08).
 {
   auto proot=root/"prov-existing";
   auto vmdir=proot/"runtime/reims-ctl/vms/Tahoe";
   fs::create_directories(vmdir);
   {std::ofstream(vmdir/"disk.qcow2")<<"x";}
   {std::ofstream(vmdir/"opencore.qcow2")<<"x";}
   lsm::runtime::Provisioner prov(proot.string());
   CHECK(prov.snapshot().state==lsm::runtime::ProvState::Idle);
   prov.set_vm_name("Tahoe");
   CHECK(prov.snapshot().state==lsm::runtime::ProvState::Ready);
   std::string pj=prov.to_json();
   CHECK(pj.find("\"state\":\"ready\"")!=std::string::npos);
   CHECK(pj.find("\"vm_exists\":true")!=std::string::npos);
   // Switching to a VM that does not exist returns to setup-required.
   prov.set_vm_name("no-such-vm");
   CHECK(prov.snapshot().state==lsm::runtime::ProvState::Idle);
   // ...but vm_exists is the global runtime-installed verdict: a
   // failed additional VM must not mark the existing Tahoe as
   // not installed (user report 2026-12-12, Mac apps 67 + Set up now).
   std::string pj2=prov.to_json();
   CHECK(pj2.find("\"vm_exists\":true")!=std::string::npos);
   CHECK(pj2.find("\"job_vm_exists\":false")!=std::string::npos);
 }

 // Per-VM Mac Apps libraries: legacy single library migrates to its
 // owner VM only; other VMs start empty and never mix apps/icons.
 {
   using namespace lsm::runtime;
   auto aroot=root/"per-vm-apps";
   auto cfgdir=aroot/"runtime/config";
   fs::create_directories(cfgdir);
   fs::create_directories(aroot/"runtime/apps/icons");
   {std::ofstream(aroot/"runtime/apps/icons/com.example.TahoeOnly.png")<<"png";}
   AppRegistry legacy((cfgdir/"apps.json").string());
   AppBundleInfo a; a.id="com.example.TahoeOnly"; a.name="TahoeOnly";
   a.bundle_path="/Applications/TahoeOnly.app"; a.source="guest";
   a.icon_path=(aroot/"runtime/apps/icons/com.example.TahoeOnly.png").string();
   legacy.upsert(a); CHECK(legacy.save());
   CHECK(migrate_legacy_app_registry(aroot.string(),"Tahoe"));
   CHECK(legacy_app_registry_owner(aroot.string())=="Tahoe");
   AppRegistry tahoe(app_registry_path(aroot.string(),"Tahoe"));
   CHECK(tahoe.load()); CHECK(tahoe.list().size()==1);
   CHECK(tahoe.list()[0].icon_path.find("apps/Tahoe/icons")!=std::string::npos);
   CHECK(fs::exists(tahoe.list()[0].icon_path));
   // Migrating again for another VM must not copy Tahoe's apps.
   CHECK(migrate_legacy_app_registry(aroot.string(),"GoldenGate"));
   AppRegistry gg(app_registry_path(aroot.string(),"GoldenGate"));
   CHECK(gg.load()); CHECK(gg.list().empty());
   CHECK(gg.icon_cache_dir().find("apps/GoldenGate/icons")!=std::string::npos);
   AppBundleInfo b; b.id="com.example.GgOnly"; b.name="GgOnly";
   b.bundle_path="/Applications/GgOnly.app"; b.source="guest";
   gg.upsert(b); CHECK(gg.save());
   AppRegistry tahoe2(app_registry_path(aroot.string(),"Tahoe"));
   CHECK(tahoe2.load()); CHECK(tahoe2.list().size()==1);
   CHECK(tahoe2.list()[0].id=="com.example.TahoeOnly");

   // Guest SSH settings are scoped per VM. An unscoped legacy
   // guest-ssh.conf (deleted GoldenGate's, 2026-12-13) must never be
   // inferred to belong to Tahoe via current VM / legacy owner.
   auto sroot=root/"per-vm-guest-ssh";
   auto scfg=sroot/"runtime/config";
   fs::create_directories(scfg/"apps");
   {std::ofstream(scfg/"apps/.legacy-owner")<<"Tahoe\n";}
   {std::ofstream(scfg/"guest-ssh.conf")
      <<"target=long0823@127.0.0.1\nkey=/keys/gg\nuser=long0823\n";}
   GuestSshConfig ssh;
   CHECK(!load_guest_ssh_config(sroot.string(),"Tahoe",ssh));
   CHECK(!load_guest_ssh_config(sroot.string(),"GoldenGate",ssh));
   // A legacy file explicitly scoped to another VM is not Tahoe's.
   {std::ofstream(scfg/"guest-ssh.conf")
      <<"vm=GoldenGate\ntarget=long0823@127.0.0.1\nkey=/keys/gg\nuser=long0823\n";}
   CHECK(!load_guest_ssh_config(sroot.string(),"Tahoe",ssh));
   CHECK(load_guest_ssh_config(sroot.string(),"GoldenGate",ssh));
   CHECK(ssh.user=="long0823"&&ssh.key=="/keys/gg");
   // Saving Tahoe's own settings quarantines the GoldenGate remnant
   // and writes a scoped per-VM file.
   CHECK(save_guest_ssh_config(sroot.string(),"Tahoe",
                               "tahoeuser@127.0.0.1","/keys/tahoe","tahoeuser"));
   CHECK(!fs::exists(scfg/"guest-ssh.conf"));
   CHECK(fs::exists(scfg/"guest-ssh.conf.unscoped.bak"));
   CHECK(load_guest_ssh_config(sroot.string(),"Tahoe",ssh));
   CHECK(ssh.vm=="Tahoe"&&ssh.user=="tahoeuser"&&ssh.key=="/keys/tahoe");
   CHECK(!load_guest_ssh_config(sroot.string(),"GoldenGate",ssh));
   // GoldenGate saves its own; deleting it leaves Tahoe untouched.
   CHECK(save_guest_ssh_config(sroot.string(),"GoldenGate",
                               "gguser@127.0.0.1","/keys/gg","gguser"));
   CHECK(load_guest_ssh_config(sroot.string(),"GoldenGate",ssh));
   CHECK(ssh.user=="gguser");
   CHECK(remove_guest_ssh_config(sroot.string(),"GoldenGate"));
   CHECK(!load_guest_ssh_config(sroot.string(),"GoldenGate",ssh));
   CHECK(load_guest_ssh_config(sroot.string(),"Tahoe",ssh));
   CHECK(ssh.user=="tahoeuser");

   // Backfill: an older GoldenGate finish wrote no guest-ssh conf.
   // Its own per-VM fresh state (ready, mastertest) recreates the
   // scoped conf; the legacy single-VM state must not backfill Tahoe.
   fs::create_directories(scfg/"guest");
   {std::ofstream(scfg/"guest/id_ed25519")<<"key";}
   {std::ofstream(scfg/"fresh-install-GoldenGate-AcctTest.state")
      <<"origin=fresh\nphase=ready\nusername=mastertest\n";}
   {std::ofstream(scfg/"fresh-install.state")
      <<"origin=fresh\nphase=ready\nusername=legacyuser\n";}
   CHECK(load_or_backfill_guest_ssh_config(
       sroot.string(),"GoldenGate-AcctTest",ssh));
   CHECK(ssh.vm=="GoldenGate-AcctTest"&&ssh.user=="mastertest");
   CHECK(fs::exists(scfg/"guest-ssh-GoldenGate-AcctTest.conf"));
   CHECK(remove_guest_ssh_config(sroot.string(),"Tahoe"));
   CHECK(!load_or_backfill_guest_ssh_config(sroot.string(),"Tahoe",ssh));
   // Switching back and forth never disturbs either VM's settings.
   CHECK(save_guest_ssh_config(sroot.string(),"Tahoe",
                               "tahoeuser@127.0.0.1","/keys/tahoe","tahoeuser"));
   for(int i=0;i<3;++i){
     CHECK(load_or_backfill_guest_ssh_config(sroot.string(),"Tahoe",ssh));
     CHECK(ssh.user=="tahoeuser");
     CHECK(load_or_backfill_guest_ssh_config(
         sroot.string(),"GoldenGate-AcctTest",ssh));
     CHECK(ssh.user=="mastertest");
   }
 }

 // Fresh-install pre-input: free choice preserved, validation before install,
 // password never persisted in state/settings JSON, payload erased.
 {
   using namespace lsm::runtime;
   FreshInstallSettings st;std::string e;
   CHECK(parse_fresh_install_settings_json(
     "{\"username\":\"taro\",\"display_name\":\"Taro \\u5c71\\u7530\",\"password\":\"secret-pw\","
     "\"language\":\"en-GB\",\"region\":\"GB\",\"keyboard\":\"com.apple.keylayout.British\","
     "\"timezone\":\"Europe/London\"}",st,e));
   CHECK(st.username=="taro");CHECK(st.language=="en-GB");CHECK(st.region=="GB");
   CHECK(st.keyboard=="com.apple.keylayout.British");CHECK(st.timezone=="Europe/London");
   CHECK(fresh_install_settings_json(st).find("secret-pw")==std::string::npos);
   FreshInstallState state;state.origin="fresh";state.phase="prepared";state.settings=st;
   fs::path froot=root/"fresh";fs::create_directories(froot);
   CHECK(save_fresh_install_state(froot.string(),state,e));
   std::ifstream sf(froot/"runtime/config/fresh-install.state");
   std::string state_text((std::istreambuf_iterator<char>(sf)),std::istreambuf_iterator<char>());
   CHECK(state_text.find("secret-pw")==std::string::npos);
   CHECK(state_text.find("taro")!=std::string::npos);
   CHECK(!mark_imported_install(froot.string(),e)); // incomplete fresh wins
   // Defaults only fill absent fields.
   FreshInstallSettings d;
   CHECK(parse_fresh_install_settings_json("{\"username\":\"alice\",\"password\":\"abcd\"}",d,e));
   CHECK(d.language=="ja-JP"&&d.region=="JP"&&d.timezone=="Asia/Tokyo");
   CHECK(d.display_name=="alice");
   // Whole-world free combinations validate (script tags, XK, input
   // methods, Etc zones, unlocalized languages with English fallback).
   for(const char* ok:{
     "{\"username\":\"alice\",\"password\":\"abcd\",\"language\":\"zh-Hans-CN\",\"region\":\"JP\",\"keyboard\":\"com.apple.inputmethod.SCIM.ITABC\",\"timezone\":\"Asia/Tokyo\"}",
     "{\"username\":\"alice\",\"password\":\"abcd\",\"language\":\"sq\",\"region\":\"XK\",\"keyboard\":\"com.apple.keylayout.Albanian\",\"timezone\":\"Europe/Belgrade\"}",
     "{\"username\":\"alice\",\"password\":\"abcd\",\"language\":\"ca-ES-valencia\",\"region\":\"AD\",\"keyboard\":\"com.apple.keylayout.Catalan\",\"timezone\":\"Etc/GMT+12\"}",
     "{\"username\":\"alice\",\"password\":\"abcd\",\"language\":\"ryu\",\"region\":\"JP\",\"keyboard\":\"com.apple.inputmethod.Kotoeri.RomajiTyping.Japanese\",\"timezone\":\"UTC\"}"}){
     FreshInstallSettings b;CHECK(parse_fresh_install_settings_json(ok,b,e));
   }
   // Invalid values rejected.
   for(const char* bad:{
     "{\"username\":\"Root\",\"password\":\"abcd\"}",
     "{\"username\":\"alice\",\"password\":\"abc\"}",
     "{\"username\":\"alice\",\"password\":\"abcd\",\"language\":\"not a tag\"}",
     "{\"username\":\"alice\",\"password\":\"abcd\",\"region\":\"JPN\"}",
     "{\"username\":\"alice\",\"password\":\"abcd\",\"keyboard\":\"bad;id\"}",
     "{\"username\":\"alice\",\"password\":\"abcd\",\"timezone\":\"../etc/passwd\"}"}){
     FreshInstallSettings b;CHECK(!parse_fresh_install_settings_json(bad,b,e));CHECK(b.password.empty());
   }
   // Payload with fixture assets.
   fs::path assets=root/"assets";fs::create_directories(assets/"guest");
   fs::create_directories(assets/"guest-agent");
   {std::ofstream(assets/"guest/lsm-offline-setup.sh")<<"#!/bin/sh\n";}
   {std::ofstream(assets/"guest/lsm-session-policy.sh")<<"#!/bin/sh\n";}
   setenv("LSM_FRESH_INSTALL_ASSET_DIR",assets.string().c_str(),1);
   std::string payload;
   if(prepare_fresh_install_payload(froot.string(),st,payload,e)){
     std::ifstream pf(fs::path(payload)/"settings");
     std::string settings_text((std::istreambuf_iterator<char>(pf)),std::istreambuf_iterator<char>());
     CHECK(settings_text.find("username=taro")!=std::string::npos);
     CHECK(settings_text.find("timezone=Europe/London")!=std::string::npos);
     CHECK(settings_text.find("secret-pw")==std::string::npos);
     CHECK(fs::exists(fs::path(payload)/"password"));
     CHECK(fs::exists(fs::path(payload)/"kcpassword"));
     CHECK(fs::exists(fs::path(payload)/"authorized_keys"));
     CHECK(!fs::exists(fs::path(payload)/"id_ed25519"));
     erase_fresh_install_payload(froot.string());
     CHECK(!fs::exists(payload));
   }else{
     std::cerr<<"payload test skipped: "<<e<<"\n";
   }
   unsetenv("LSM_FRESH_INSTALL_ASSET_DIR");
   st.wipe_password();CHECK(st.password.empty());
 }
 // Setup options: csr profiles/custom/boot-args, storage, temporary state
 {
   using namespace lsm::runtime;
   CsrOptions o;std::string e;
   CHECK(parse_csr_options_json("{}",o,e));
   CHECK(o.profile=="sip"&&o.value==0&&o.temporary&&o.boot_args.empty());
   CHECK(parse_csr_options_json("{\"username\":\"alice\",\"csr_profile\":\"minimal\"}",o,e));
   CHECK(o.value==0x2);
   CHECK(parse_csr_options_json("{\"csr_profile\":\"oclp\",\"csr_temporary\":false}",o,e));
   CHECK(o.value==0xFFF&&!o.temporary);
   CHECK(parse_csr_options_json("{\"csr_profile\":\"custom\",\"csr_custom\":\"0x8f3\"}",o,e));
   CHECK(o.value==0x8F3);
   CHECK(parse_csr_options_json("{\"csr_profile\":\"custom\",\"csr_custom\":4095}",o,e));
   CHECK(o.value==4095);
   // Untouched custom field does not break a named profile.
   CHECK(parse_csr_options_json("{\"csr_profile\":\"sip\",\"csr_custom\":\"\"}",o,e));
   for(const char* bad:{
     "{\"csr_profile\":\"everything\"}",
     "{\"csr_profile\":\"custom\"}",
     "{\"csr_profile\":\"custom\",\"csr_custom\":\"0x\"}",
     "{\"csr_profile\":\"custom\",\"csr_custom\":\"0xZZ\"}",
     "{\"csr_profile\":\"custom\",\"csr_custom\":\"0x123456789\"}",
     "{\"csr_profile\":\"custom\",\"csr_custom\":\"123\"}",
     "{\"csr_profile\":\"custom\",\"csr_custom\":-1}",
     "{\"csr_profile\":\"custom\",\"csr_custom\":1.5}",
     "{\"csr_profile\":\"custom\",\"csr_custom\":4294967296}",
     "{\"csr_temporary\":\"yes\"}",
     "{\"boot_args\":42}",
     "not json",
     "{\"csr_profile\":\"sip\"} trailing"}){
     CsrOptions b;CHECK(!parse_csr_options_json(bad,b,e));CHECK(!e.empty());
   }
   // Parsing records boot-args without demanding confirmation: whether
   // confirmation is required depends on the value already in OpenCore
   // and is enforced when applying. Control characters are rejected.
   CHECK(parse_csr_options_json("{\"boot_args\":\"-v\"}",o,e));
   CHECK(o.boot_args=="-v"&&!o.boot_args_confirmed);
   CHECK(parse_csr_options_json(
     "{\"boot_args\":\"-v keepsyms=1\",\"boot_args_confirmed\":true}",o,e));
   CHECK(o.boot_args=="-v keepsyms=1"&&o.boot_args_confirmed);
   // boot_args_set distinguishes "leave unchanged" from "clear to empty"
   // (post-install SIP settings edit).
   CHECK(parse_csr_options_json(
     "{\"csr_profile\":\"sip\",\"boot_args\":\"\",\"boot_args_set\":true}",o,e));
   CHECK(o.boot_args.empty()&&o.boot_args_set);
   CHECK(parse_csr_options_json("{\"csr_profile\":\"sip\"}",o,e));
   CHECK(!o.boot_args_set);
   CHECK(csr_options_json(o).find("\"boot_args_set\":false")!=std::string::npos);
   CHECK(!parse_csr_options_json(
     "{\"boot_args\":\"-v\\nfoo\",\"boot_args_confirmed\":true}",o,e));
   std::string long_args="{\"boot_args\":\""+std::string(513,'a')+
                         "\",\"boot_args_confirmed\":true}";
   CHECK(!parse_csr_options_json(long_args,o,e));
   std::string js=csr_options_json(o);
   CHECK(js.find("\"csr_profile\":\"sip\"")!=std::string::npos);
   CHECK(js.find("\"value_hex\":\"0xFFF\"")!=std::string::npos);
   CHECK(js.find("\"danger\":\"high\"")!=std::string::npos);
   CHECK(js.find("CSR_ALLOW_UNRESTRICTED_FS")!=std::string::npos);

   // Storage inspect: relative rejected, missing path not created,
   // existing dir probed writable, file rejected.
   StorageInfo info;
   CHECK(!inspect_storage_path("relative/path",info,e));
   fs::path missing=root/"storage-missing";
   CHECK(inspect_storage_path(missing.string(),info,e));
   CHECK(!info.exists&&info.writable&&info.free_bytes>0&&info.total_bytes>=info.free_bytes);
   CHECK(!fs::exists(missing));
   CHECK(inspect_storage_path(root.string(),info,e));
   CHECK(info.exists&&info.writable);
   fs::path a_file=root/"storage-file";{std::ofstream(a_file)<<"x";}
   CHECK(!inspect_storage_path(a_file.string(),info,e));
   CHECK(info.exists&&!info.writable);
   CHECK(storage_info_json(info).find("\"has_vm\":false")!=std::string::npos);
   CHECK(storage_info_json(info).find("\"is_tmpfs\"")!=std::string::npos);
   CHECK(storage_info_json(info).find("\"filesystem_type\"")!=std::string::npos);
   if(inspect_storage_path("/tmp",info,e)&&info.is_tmpfs)
     CHECK(info.warning.find("RAM-backed")!=std::string::npos);

   // Prepare: selected folder gains LSM-Runtime, layout created, reims
   // assets symlinked from the current root, existing entries kept.
   fs::path current=root/"storage-current";
   fs::create_directories(current/"runtime/reims-ctl/qemu/current/bin");
   fs::create_directories(current/"cache/cargo/bin");
   {std::ofstream(current/"runtime/reims-ctl/install.toml")<<"x";}
   {std::ofstream(current/"cache/cargo/bin/reims-ctl")<<"x";}
   fs::path selected=root/"storage-selected";fs::create_directories(selected);
   std::string new_root;
   CHECK(prepare_storage_root(selected.string(),current.string(),new_root,info,e));
   CHECK(new_root==(selected/"LSM-Runtime").string());
   CHECK(info.exists&&info.writable&&info.path==new_root);
   CHECK(fs::is_directory(fs::path(new_root)/"runtime/reims-ctl/vms"));
   CHECK(fs::is_directory(fs::path(new_root)/"cache/cargo/bin"));
   CHECK(fs::is_directory(fs::path(new_root)/"runtime/config"));
   CHECK(fs::is_directory(fs::path(new_root)/"logs"));
   CHECK(fs::is_directory(fs::path(new_root)/"fs"));
   CHECK(fs::is_symlink(fs::path(new_root)/"runtime/reims-ctl/qemu"));
   CHECK(fs::is_symlink(fs::path(new_root)/"runtime/reims-ctl/install.toml"));
   CHECK(fs::is_symlink(fs::path(new_root)/"cache/cargo/bin/reims-ctl"));
   // Idempotent, and a pre-existing entry is never overwritten.
   fs::remove(fs::path(new_root)/"runtime/reims-ctl/install.toml");
   {std::ofstream(fs::path(new_root)/"runtime/reims-ctl/install.toml")<<"mine";}
   std::string again;
   CHECK(prepare_storage_root(selected.string(),current.string(),again,info,e));
   CHECK(again==new_root);
   CHECK(!fs::is_symlink(fs::path(new_root)/"runtime/reims-ctl/install.toml"));
   // An existing LSM root is used as-is; VM data is detected.
   fs::create_directories(fs::path(new_root)/"runtime/reims-ctl/vms/vm1");
   {std::ofstream(fs::path(new_root)/"runtime/reims-ctl/vms/vm1/disk.qcow2")<<"x";}
   CHECK(prepare_storage_root(new_root,current.string(),again,info,e));
   CHECK(again==new_root);
   CHECK(inspect_storage_path(new_root,info,e));
   CHECK(info.has_existing_data&&info.has_vm);
   CHECK(inspect_storage_path(selected.string(),info,e));
   CHECK(info.has_existing_data&&info.has_vm);  // via LSM-Runtime child

   // boot-args config read/set: absent, set, Delete entry, empty,
   // XML escaping, csr + SMBIOS identity untouched.
   fs::path cfgp=root/"boot-args-config.plist";
   {std::ofstream f(cfgp);f<<"<?xml version=\"1.0\"?>\n<plist version=\"1.0\">\n<dict>\n"
     "\t<key>PlatformInfo</key>\n\t<dict>\n\t\t<key>Generic</key>\n\t\t<dict>\n"
     "\t\t\t<key>SystemProductName</key>\n\t\t\t<string>iMac20,1</string>\n"
     "\t\t\t<key>SystemSerialNumber</key>\n\t\t\t<string>C02ABC123PN5</string>\n"
     "\t\t</dict>\n\t</dict>\n</dict>\n</plist>\n";}
   std::string args="unset",backup;bool present=true;
   CHECK(opencore_config_read_boot_args(cfgp.string(),args,present,e));
   CHECK(!present&&args.empty());
   CHECK(opencore_config_set_csr(cfgp.string(),0x02,backup,e));
   CHECK(opencore_config_set_boot_args(cfgp.string(),"-v keepsyms=1",backup,e));
   CHECK(fs::exists(backup));
   CHECK(opencore_config_read_boot_args(cfgp.string(),args,present,e));
   CHECK(present&&args=="-v keepsyms=1");
   {std::ifstream f(cfgp);std::string xml((std::istreambuf_iterator<char>(f)),
        std::istreambuf_iterator<char>());
    CHECK(xml.find("<string>boot-args</string>")!=std::string::npos);
    CHECK(xml.find("<string>csr-active-config</string>")!=std::string::npos);
    CHECK(xml.find("C02ABC123PN5")!=std::string::npos);}
   uint32_t csr=0;CHECK(opencore_config_read_csr(cfgp.string(),csr,present,e));
   CHECK(present&&csr==0x02);
   CHECK(opencore_config_set_boot_args(cfgp.string(),"a=1&b=<2>",backup,e));
   CHECK(opencore_config_read_boot_args(cfgp.string(),args,present,e));
   CHECK(present&&args=="a=1&b=<2>");
   CHECK(opencore_config_set_boot_args(cfgp.string(),"",backup,e));
   CHECK(opencore_config_read_boot_args(cfgp.string(),args,present,e));
   CHECK(present&&args.empty());
   CHECK(!opencore_config_set_boot_args(cfgp.string(),"-v\nfoo",backup,e));

   // Temporary CSR state file round-trip (apply/restore need a real
   // qcow2 and are covered by the config-level checks above).
   TemporaryCsrState st,back;
   st.vm_name="lsm-default";
   st.opencore_qcow2=(root/"vm/opencore.qcow2").string();
   st.original_csr=0;st.original_present=false;st.applied_csr=0xFFF;
   st.original_boot_args="";st.applied_boot_args="-v keepsyms=1 debug=0x100";
   st.temporary=true;st.boot_seen=true;
   st.backup_path=(root/"vm/opencore.qcow2.bak-sip-test").string();
   CHECK(save_temporary_csr_state(new_root,st,e));
   // State is per-VM so adjusting one VM never touches another.
   CHECK(fs::exists(fs::path(new_root)/"runtime/config/sip/lsm-default.conf"));
   CHECK(!fs::exists(fs::path(new_root)/"runtime/config/temporary-csr.conf"));
   CHECK(load_temporary_csr_state(new_root,"lsm-default",back));
   CHECK(back.backup_path==st.backup_path);
   CHECK(!load_temporary_csr_state(new_root,"other-vm",back));
   CHECK(load_temporary_csr_state(new_root,back));
   CHECK(back.vm_name==st.vm_name&&back.opencore_qcow2==st.opencore_qcow2);
   CHECK(back.original_csr==0&&!back.original_present&&back.applied_csr==0xFFF);
   CHECK(back.original_boot_args.empty());
   CHECK(back.applied_boot_args=="-v keepsyms=1 debug=0x100");
   CHECK(back.temporary&&back.boot_seen);
   // Queued (pending) apply/restore round-trips for next-start handling.
   st.pending_apply=true;st.pending_profile="minimal";st.pending_csr=0x2;
   st.pending_boot_args="";st.pending_boot_args_set=true;st.pending_temporary=false;
   CHECK(save_temporary_csr_state(new_root,st,e));
   CHECK(load_temporary_csr_state(new_root,"lsm-default",back));
   CHECK(back.pending_apply&&back.pending_profile=="minimal"&&back.pending_csr==0x2);
   CHECK(back.pending_boot_args_set&&!back.pending_temporary&&!back.pending_restore);
   st.pending_apply=false;
   clear_temporary_csr_state(new_root,"lsm-default");
   CHECK(!load_temporary_csr_state(new_root,"lsm-default",back));
   // Legacy single-file state migrates on save.
   {std::error_code ec;fs::create_directories(
      fs::path(new_root)/"runtime/config",ec);
    std::ofstream legacy(fs::path(new_root)/"runtime/config/temporary-csr.conf");
    legacy<<"vm_name=legacy-vm\nopencore_qcow2=/x/opencore.qcow2\n"
          <<"original_csr=0\napplied_csr=4095\ntemporary=true\n";}
   CHECK(load_temporary_csr_state(new_root,"legacy-vm",back));
   CHECK(back.applied_csr==0xFFF);
   CHECK(save_temporary_csr_state(new_root,back,e));
   CHECK(!fs::exists(fs::path(new_root)/"runtime/config/temporary-csr.conf"));
   CHECK(fs::exists(fs::path(new_root)/"runtime/config/sip/legacy-vm.conf"));
   clear_temporary_csr_state(new_root,"legacy-vm");
   bool restored=true;
   CHECK(restore_temporary_csr(new_root,e,restored));  // no state: no-op
   CHECK(!restored);
   st.temporary=false;
   CHECK(save_temporary_csr_state(new_root,st,e));
   CHECK(restore_temporary_csr(new_root,e,restored));  // permanent: clear only
   CHECK(!restored);
   CHECK(!load_temporary_csr_state(new_root,back));
 }
 // USB passthrough candidates: Apple + Bluetooth (device- or
 // interface-class e0/01/01) + Wi-Fi (ieee80211 child); hubs and
 // unrelated devices are excluded. Fixture mirrors a real host with a
 // Realtek Bluetooth dongle and a Realtek USB Wi-Fi adapter.
 {
   auto sysfs=root/"sysfs-usb";fs::create_directories(sysfs);
   auto dev=[&](const std::string& name,const std::string& vendor,const std::string& product,
                const std::string& bus,const std::string& addr,const std::string& cls,
                const std::string& sub,const std::string& proto,const std::string& prod){
     auto d=sysfs/name;fs::create_directories(d);
     auto put=[&](const std::string& f,const std::string& v){std::ofstream(d/f)<<v<<"\n";};
     put("idVendor",vendor);put("idProduct",product);put("busnum",bus);put("devnum",addr);
     put("bDeviceClass",cls);put("bDeviceSubClass",sub);put("bDeviceProtocol",proto);
     if(!prod.empty())put("product",prod);
     return d;
   };
   dev("1-4","2c0a","8761","1","2","e0","01","01","Bluetooth Radio");
   auto wifi=dev("1-8.2","35bc","0108","1","6","00","00","00","802.11ax WLAN Adapter");
   fs::create_directories(wifi/"1-8.2:1.0"/"ieee80211"/"phy0");
   {std::ofstream(wifi/"1-8.2:1.0"/"bInterfaceClass")<<"ff\n";
    std::ofstream(wifi/"1-8.2:1.0"/"bInterfaceSubClass")<<"ff\n";
    std::ofstream(wifi/"1-8.2:1.0"/"bInterfaceProtocol")<<"ff\n";}
   // Interface-class-only Bluetooth (composite device, class ef).
   auto bt2=dev("1-9","0a5c","21e8","1","9","ef","02","01","");
   fs::create_directories(bt2/"1-9:1.0");
   {std::ofstream(bt2/"1-9:1.0"/"bInterfaceClass")<<"e0\n";
    std::ofstream(bt2/"1-9:1.0"/"bInterfaceSubClass")<<"01\n";
    std::ofstream(bt2/"1-9:1.0"/"bInterfaceProtocol")<<"01\n";}
   dev("1-10","05ac","12a8","1","10","00","00","00","iPhone");
   dev("1-8","0bda","5411","1","3","09","00","02","4-Port USB 2.0 Hub");
   dev("1-8.1.3","046d","c08b","1","11","00","00","00","USB Receiver");
   auto found=lsm::runtime::enumerate_usb_passthrough_devices(sysfs);
   CHECK(found.size()==4);
   if(found.size()==4){
     CHECK(found[0].kind=="bluetooth"&&found[0].vendor==0x2c0a&&found[0].product==0x8761);
     CHECK(found[0].name=="Bluetooth Radio");
     CHECK(found[1].kind=="wifi"&&found[1].vendor==0x35bc&&found[1].address==6);
     CHECK(found[2].kind=="bluetooth"&&found[2].vendor==0x0a5c);
     CHECK(found[3].kind=="apple"&&found[3].vendor==0x05ac);
   }
   CHECK(lsm::runtime::enumerate_usb_passthrough_devices(root/"no-such-dir").empty());
 }
 // General USB passthrough: every non-hub device is listed with a
 // persistent identity (serial when meaningful, else physical port),
 // the selection round-trips, and udev rules cover exactly the
 // selected vendor:product pairs.
 {
   auto sysfs=root/"sysfs-usb"; // fixture from the candidate test above
   auto all=lsm::runtime::enumerate_usb_devices(sysfs.string(),"/nonexistent-dev-bus-usb");
   CHECK(all.size()==5); // hub excluded, mouse receiver included
   const lsm::runtime::UsbHostDevice* mouse=nullptr;
   const lsm::runtime::UsbHostDevice* bt=nullptr;
   for(auto&d:all){
     if(d.vendor==0x046d)mouse=&d;
     if(d.vendor==0x2c0a)bt=&d;
     CHECK(!d.writable);
     CHECK(d.qid==lsm::runtime::usb_qid_for_key(d.key));
   }
   CHECK(mouse&&mouse->key=="046d:c08b:p:1-8.1.3"); // no serial -> port path
   CHECK(bt&&bt->kind=="bluetooth");
   CHECK(lsm::runtime::usb_device_key(0x2109,0x2817,"000000000","1-13")=="2109:2817:p:1-13");
   CHECK(lsm::runtime::usb_device_key(0x046d,0xc08b,"1173336D3531","1-8.1.3")==
         "046d:c08b:s:1173336D3531");
   std::map<std::string,std::string> sel{{"046d:c08b:s:1173336D3531","Logitech G502"},
                                         {"046d:c08b:p:1-8.1.3","Receiver"},
                                         {"2c0a:8761:p:1-4","Bluetooth Radio"}};
   auto round=lsm::runtime::usb_selection_parse(lsm::runtime::usb_selection_serialize(sel));
   CHECK(round==sel);
   CHECK(lsm::runtime::usb_selection_parse("# comment\n\ngarbage\n").empty());
   std::string rules=lsm::runtime::usb_udev_rules(sel);
   CHECK(rules.find("ATTRS{idVendor}==\"046d\"")!=std::string::npos);
   CHECK(rules.find("ATTRS{idVendor}==\"2c0a\"")!=std::string::npos);
   CHECK(rules.find("TAG+=\"uaccess\"")!=std::string::npos);
   CHECK(!lsm::runtime::usb_host_driver_bound("1-8.1.3",sysfs.string()));
   {auto iface=sysfs/"1-8.1.3"/"1-8.1.3:1.0";fs::create_directories(iface);
    std::error_code sec;fs::create_directory_symlink("/sys/bus/usb/drivers/hid-generic",iface/"driver",sec);
    CHECK(lsm::runtime::usb_host_driver_bound("1-8.1.3",sysfs.string()));}
   // Same vendor:product selected twice -> one rule.
   CHECK(rules.find("046d",rules.find("046d")+4)==std::string::npos);
 }
 // USB precision: placeholder serials, Apple ECID identity across
 // DFU/Recovery, interface-level hubs, Billboard exclusion,
 // composite kind, and info-usb claim parsing.
 {
   using namespace lsm::runtime;
   CHECK(usb_device_key(0x2109,0x8817,"0000000000000001","1-13.5")=="2109:8817:p:1-13.5");
   CHECK(usb_device_key(0x35bc,0x0108,"00e04c000001","1-8.2")=="35bc:0108:p:1-8.2");
   CHECK(usb_device_key(0x046d,0xc08b,"111111111111","1-8.1.3")=="046d:c08b:p:1-8.1.3");
   std::string dfu="CPID:8015 CPRV:11 CPFM:03 SCEP:01 BDID:06 ECID:00196192006BA02E IBFL:3C";
   std::string rec="SDOM:01 CPID:8015 CPRV:11 CPFM:03 SCEP:01 BDID:06 ECID:00196192006ba02e IBFL:3D SRNM:[GHKX811EJCLL]";
   CHECK(usb_device_key(0x05ac,0x1227,dfu,"1-5")=="05ac:ecid:00196192006BA02E");
   CHECK(usb_device_key(0x05ac,0x1281,rec,"1-5")=="05ac:ecid:00196192006BA02E");
   UsbHostDevice apple;apple.vendor=0x05ac;apple.product=0x1281;apple.serial=rec;
   apple.key=usb_device_key(apple.vendor,apple.product,apple.serial,"1-5");
   // Legacy selection key recorded in DFU mode matches Recovery.
   CHECK(usb_key_matches_device("05ac:1227:s:"+dfu,apple));
   CHECK(!usb_key_matches_device("05ac:1227:s:ECID:00196192006BA02F",apple));
   std::map<std::string,std::string> esel{{apple.key,"Apple Mobile Device"}};
   std::string erules=usb_udev_rules(esel);
   CHECK(erules.find("ATTRS{idProduct}==\"1227\"")!=std::string::npos);
   CHECK(erules.find("ATTRS{idProduct}==\"1281\"")!=std::string::npos);
   // info usb: dummy 1.5 Mb/s is present but not claimed for a
   // 480 Mb/s host device; genuine low-speed stays claimed.
   std::string info="  Device 0.2, Port 2, Speed 1.5 Mb/s, Product QEMU USB Host, ID: lsmusb_abc\n"
                    "  Device 0.3, Port 3, Speed 480 Mb/s, Product iPhone, ID: lsmusb_def\n";
   auto dummy=usb_info_usb_entry(info,"lsmusb_abc",480);
   CHECK(dummy.present&&!dummy.claimed);
   CHECK(usb_info_usb_entry(info,"lsmusb_abc",1.5).claimed);
   CHECK(usb_info_usb_entry(info,"lsmusb_def",480).claimed);
   CHECK(!usb_info_usb_entry(info,"lsmusb_missing",480).present);
   // Interface-level hub + Billboard excluded; composite HID kind.
   auto sysfs=root/"sysfs-usb2";fs::create_directories(sysfs);
   auto dev=[&](const std::string& name,const std::string& vendor,const std::string& product,
                const std::string& cls,const std::string& iface_cls){
     auto d=sysfs/name;fs::create_directories(d);
     auto put=[&](const std::string& f,const std::string& v){std::ofstream(d/f)<<v<<"\n";};
     put("idVendor",vendor);put("idProduct",product);put("busnum","1");put("devnum","2");
     put("bDeviceClass",cls);put("bDeviceSubClass","00");put("bDeviceProtocol","00");
     if(!iface_cls.empty()){
       auto i=d/(name+":1.0");fs::create_directories(i);
       std::ofstream(i/"bInterfaceClass")<<iface_cls<<"\n";
       std::ofstream(i/"bInterfaceSubClass")<<"00\n";
       std::ofstream(i/"bInterfaceProtocol")<<"00\n";
     }
     return d;
   };
   dev("1-2","2109","2817","00","09");   // hub at interface level only
   dev("1-3","2109","8817","11","");     // USB-C Billboard
   auto kb=dev("1-4","1a2c","4324","00","ff"); // vendor iface first
   {auto i=kb/"1-4:1.1";fs::create_directories(i);
    std::ofstream(i/"bInterfaceClass")<<"03\n";
    std::ofstream(i/"bInterfaceSubClass")<<"01\n";
    std::ofstream(i/"bInterfaceProtocol")<<"01\n";}
   auto all=enumerate_usb_devices(sysfs.string(),"/nonexistent-dev-bus-usb");
   CHECK(all.size()==1);
   if(all.size()==1)CHECK(all[0].kind=="hid");
 }

 // Graphical-session env recovery (pkexec from a detached lsmd must
 // reach the desktop polkit agent, not a textual agent on /dev/tty).
 {
   auto runtime=root/"run-user";auto x11=root/"x11-unix";auto home=root/"home";
   fs::create_directories(runtime);fs::create_directories(x11);fs::create_directories(home);
   std::ofstream(runtime/"bus");std::ofstream(runtime/"wayland-1");
   std::ofstream(runtime/"wayland-1.lock");std::ofstream(runtime/"xauth_new");
   std::ofstream(x11/"X0");std::ofstream(x11/"X1");
   // Detached daemon: nothing set -> everything recovered.
   auto up=lsm::runtime::graphical_session_env_updates({},runtime,x11,home);
   CHECK(up["XDG_RUNTIME_DIR"]==runtime.string());
   CHECK(up["DBUS_SESSION_BUS_ADDRESS"]=="unix:path="+(runtime/"bus").string());
   CHECK(up["DISPLAY"]==":0");
   CHECK(up["WAYLAND_DISPLAY"]=="wayland-1");
   CHECK(up["XAUTHORITY"]==(runtime/"xauth_new").string());
   // Stale values from a previous login are replaced.
   std::map<std::string,std::string> stale{
     {"XDG_RUNTIME_DIR","/run/user/9999"},
     {"DBUS_SESSION_BUS_ADDRESS","unix:path=/run/user/9999/bus"},
     {"DISPLAY",":9"},{"WAYLAND_DISPLAY","wayland-9"},
     {"XAUTHORITY","/run/user/9999/xauth_old"}};
   up=lsm::runtime::graphical_session_env_updates(stale,runtime,x11,home);
   CHECK(up["DISPLAY"]==":0"&&up["WAYLAND_DISPLAY"]=="wayland-1");
   CHECK(up["XAUTHORITY"]==(runtime/"xauth_new").string());
   CHECK(up.count("DBUS_SESSION_BUS_ADDRESS")==1);
   // Live values are left alone.
   std::map<std::string,std::string> live{
     {"XDG_RUNTIME_DIR",runtime.string()},
     {"DBUS_SESSION_BUS_ADDRESS","unix:path="+(runtime/"bus").string()},
     {"DISPLAY",":1"},{"WAYLAND_DISPLAY","wayland-1"},
     {"XAUTHORITY",(runtime/"xauth_new").string()}};
   CHECK(lsm::runtime::graphical_session_env_updates(live,runtime,x11,home).empty());
   CHECK(lsm::runtime::graphical_display_number(":0.0")==0);
   CHECK(lsm::runtime::graphical_display_number("otherhost:0")==-1);
 }
 {
   auto cand=lsm::runtime::usb_permission_argv_candidates(
     "/tmp/rules","script",true,true,"/usr/bin/ksshaskpass");
   CHECK(cand.size()==2&&cand[0][0]=="pkexec"&&cand[1][0]=="sudo"&&cand[1][1]=="-A");
   CHECK(lsm::runtime::usb_permission_argv_candidates(
     "/tmp/rules","script",false,true,"").empty());
   CHECK(lsm::runtime::usb_permission_textual_agent_failure(
     "Error creating textual authentication agent: /dev/tty"));
   CHECK(!lsm::runtime::usb_permission_textual_agent_failure("Request dismissed"));
 }

 // Additional-VM install catalog + checks.
 {
   using namespace lsm::runtime;
   VmOsKind kind;
   CHECK(parse_vm_os_kind("tahoe",kind)&&kind==VmOsKind::Tahoe);
   CHECK(parse_vm_os_kind("Golden-Gate",kind)&&kind==VmOsKind::GoldenGate);
   CHECK(parse_vm_os_kind("el-capitan",kind)&&kind==VmOsKind::ElCapitan);
   CHECK(parse_vm_os_kind("mojave",kind)&&kind==VmOsKind::Mojave);
   CHECK(parse_vm_os_kind("high_sierra",kind)&&kind==VmOsKind::HighSierra);
   CHECK(!parse_vm_os_kind("windows",kind));
   CHECK(vm_os_catalog().size()==16);
   CHECK(vm_os_info(VmOsKind::Tahoe).support==VmOsSupport::Supported);
   CHECK(vm_os_info(VmOsKind::GoldenGate).support==VmOsSupport::Experimental);
   CHECK(std::string(vm_os_info(VmOsKind::GoldenGate).gpu).find("unverified")!=std::string::npos);
   CHECK(vm_os_info(VmOsKind::ElCapitan).support==VmOsSupport::Planned);
   CHECK(vm_os_info(VmOsKind::Mojave).support==VmOsSupport::Planned);
   std::vector<std::string> existing={"Tahoe","GoldenGate","Tahoe-2"};
   CHECK(unique_vm_name("Tahoe",existing)=="Tahoe-3");
   CHECK(unique_vm_name("Mojave",existing)=="Mojave");
   const uint64_t gib=1024ull*1024*1024;
   auto ok=check_vm_install(VmOsKind::Tahoe,"",existing,500*gib);
   CHECK(ok.ok&&ok.vm_name=="Tahoe-3");
   auto dup=check_vm_install(VmOsKind::Tahoe,"Tahoe",existing,500*gib);
   CHECK(!dup.ok&&dup.error.find("already exists")!=std::string::npos);
   auto small=check_vm_install(VmOsKind::GoldenGate,"",existing,10*gib);
   CHECK(!small.ok&&small.error.find("Not enough free space")!=std::string::npos);
   // Effective Golden Gate capacity: prepared installer + offloaded
   // work disk needs only the target disk on the root filesystem.
   CHECK(goldengate_required_bytes(root.string(),77*gib)==160*gib);
   fs::create_directories(root/"goldengate");
   {std::ofstream(root/"goldengate"/"installer-fresh.img")<<"x";}
   setenv("LSM_GG_WORK_DIR","/mnt/ntfs-sda1/lsm-gg-work",1);
   CHECK(goldengate_required_bytes(root.string(),77*gib)==60*gib);
   auto gg_ok=check_vm_install(VmOsKind::GoldenGate,"",existing,77*gib,
                               goldengate_required_bytes(root.string(),77*gib));
   CHECK(gg_ok.ok&&gg_ok.vm_name=="GoldenGate-2");
   unsetenv("LSM_GG_WORK_DIR");
   CHECK(goldengate_disk_path(root.string(),"GoldenGate-3",77*gib)
         ==(root/"runtime"/"reims-ctl"/"vms"/"GoldenGate-3"/"disk.qcow2").string());
   setenv("LSM_GG_VM_DIR","/mnt/ntfs-sda1/lsm-vms",1);
   CHECK(goldengate_disk_path(root.string(),"GoldenGate-3",32*gib)
         =="/mnt/ntfs-sda1/lsm-vms/GoldenGate-3/disk.qcow2");
   unsetenv("LSM_GG_VM_DIR");
   auto planned=check_vm_install(VmOsKind::Mojave,"",existing,500*gib);
   CHECK(!planned.ok&&planned.error.find("cannot be installed")!=std::string::npos);
   // Legacy profiles: defined for every planned kind, none for modern.
   for(auto&os:vm_os_catalog()){
     auto*profile=vm_legacy_profile(os.kind);
     if(os.support==VmOsSupport::Planned){CHECK(profile!=nullptr);
       CHECK(!legacy_promotion_blockers(os.kind).empty());}
     else CHECK(profile==nullptr);
   }
   // Direct Apple .dmg only for El Capitan/Sierra; App Store kinds
   // must not get an invented download URL.
   auto ec=legacy_installer_plan(VmOsKind::ElCapitan,"/tmp/lsm-legacy");
   CHECK(ec.ok&&ec.destination=="/tmp/lsm-legacy/InstallMacOSX.dmg");
   CHECK(apple_official_installer_url(ec.url));
   auto si=legacy_installer_plan(VmOsKind::Sierra,"/tmp/lsm-legacy");
   CHECK(si.ok&&si.destination=="/tmp/lsm-legacy/InstallOS.dmg");
   auto mj=legacy_installer_plan(VmOsKind::Mojave,"/tmp/lsm-legacy");
   CHECK(!mj.ok&&mj.url.empty()&&mj.error.find("App Store")!=std::string::npos);
   CHECK(!legacy_installer_plan(VmOsKind::Tahoe,"/tmp").ok);
   // macrecovery route (OpenCorePkg 1.0.8 board-id/MLB list).
   CHECK(macrecovery_command(VmOsKind::Mojave).find("-b Mac-7BA5B2DFE22DDD8C -m 00000000000KXPG00")!=std::string::npos);
   CHECK(macrecovery_command(VmOsKind::ElCapitan).find("-b Mac-FFE5EF870D7BA81A -m 00000000000GQRX00")!=std::string::npos);
   CHECK(macrecovery_command(VmOsKind::Lion).find("Mac-C3EC7CD22292981F")!=std::string::npos);
   CHECK(macrecovery_command(VmOsKind::Tahoe).find("-os latest")!=std::string::npos);
   CHECK(macrecovery_command(VmOsKind::GoldenGate).empty());
   CHECK(parse_vm_os_kind("mountain-lion",kind)&&kind==VmOsKind::MountainLion);
   // Host allowlist is exact: lookalikes and mirrors are refused.
   CHECK(!apple_official_installer_url("https://updates-http.cdn-apple.com.evil.example/x.dmg"));
   CHECK(!apple_official_installer_url("https://example.com/InstallMacOSX.dmg"));
   CHECK(!apple_official_installer_url("ftp://updates.cdn-apple.com/x.dmg"));
   CHECK(apple_official_installer_url("https://support.apple.com/en-us/102662"));
   // Legacy device deltas: e1000 + std VGA, never virtio-net/reims.
   CHECK(std::string(vm_legacy_profile(VmOsKind::Mojave)->nic_device)=="e1000-82545em");
   CHECK(std::string(vm_legacy_profile(VmOsKind::ElCapitan)->gpu_device).find("VGA")!=std::string::npos);
   // Verified profiles (isolated VMs 2026-12-12/13) supersede the
   // earlier MacPro7,1/iMac18,3/MacPro5,1 design guesses.
   CHECK(std::string(vm_os_info(VmOsKind::BigSur).smbios)=="iMac20,1");
   CHECK(std::string(vm_os_info(VmOsKind::Ventura).smbios)=="iMac20,1");
   CHECK(std::string(vm_os_info(VmOsKind::Catalina).smbios)=="iMac19,1");
   CHECK(std::string(vm_os_info(VmOsKind::Mojave).smbios)=="iMac19,1");
   CHECK(std::string(vm_os_info(VmOsKind::ElCapitan).smbios)=="iMac15,1");
   CHECK(std::string(vm_legacy_profile(VmOsKind::ElCapitan)->qemu_cpu).find("Skylake")!=std::string::npos);
   CHECK(std::string(vm_legacy_profile(VmOsKind::Mojave)->usb_device).find("ehci")!=std::string::npos);
   CHECK(std::string(vm_legacy_profile(VmOsKind::Catalina)->usb_device).find("ehci")!=std::string::npos);
   CHECK(std::string(vm_legacy_profile(VmOsKind::BigSur)->nic_device)=="virtio-net-pci");
   // Frame-proven releases list only remaining blockers (LSM-side
   // install/registration), not the demonstrated install gates.
   for(auto k:{VmOsKind::BigSur,VmOsKind::Mojave,VmOsKind::ElCapitan}){
     auto b=legacy_promotion_blockers(k);
     CHECK(b.size()==3);
     bool lsm_side=false;for(auto&x:b)if(x.find("LSM")!=std::string::npos)lsm_side=true;
     CHECK(lsm_side);
   }
   CHECK(legacy_promotion_blockers(VmOsKind::Ventura).size()==3);
   CHECK(legacy_promotion_blockers(VmOsKind::Sierra).size()==6);
   auto bad=check_vm_install(VmOsKind::Tahoe,"../escape",existing,500*gib);
   CHECK(!bad.ok);
   // Golden Gate command template resolution.
   setenv("LSM_GOLDENGATE_INSTALL_CMD","run --vm {vm} --root {root} --disk {disk}",1);
   std::string cmd=goldengate_install_command("/r","/e","GoldenGate-2","/r/disk.qcow2");
   CHECK(cmd.find("'GoldenGate-2'")!=std::string::npos);
   CHECK(cmd.find("'/r/disk.qcow2'")!=std::string::npos);
   unsetenv("LSM_GOLDENGATE_INSTALL_CMD");
   CHECK(goldengate_install_command(root.string(),root.string(),"X","/d").empty());
   // Bundled standard script is discovered under share/lsm.
   fs::create_directories(root/"share"/"lsm");
   {std::ofstream(root/"share"/"lsm"/"goldengate-install.sh")<<"#!/bin/sh\n";}
   std::string bundled=goldengate_install_command(root.string(),root.string(),"GoldenGate-2","/r/disk.qcow2");
   CHECK(bundled.find("goldengate-install.sh")!=std::string::npos);
   CHECK(bundled.find("--vm 'GoldenGate-2'")!=std::string::npos);
   std::string with_acct=goldengate_install_command(
       root.string(),root.string(),"GoldenGate-2","/r/disk.qcow2",
       "/r/cache/tmp/lsm-payload");
   CHECK(with_acct.find("--account-payload '/r/cache/tmp/lsm-payload'")
         !=std::string::npos);
   // Per-VM fresh-install state does not clobber another VM's state.
   FreshInstallState a;a.origin="fresh";a.phase="ready";a.settings.username="alice";
   FreshInstallState b;b.origin="fresh";b.phase="installing";b.settings.username="bob";
   std::string e;
   CHECK(save_fresh_install_state(root.string(),"Tahoe",a,e));
   CHECK(save_fresh_install_state(root.string(),"Tahoe-2",b,e));
   FreshInstallState la,lb;
   CHECK(load_fresh_install_state(root.string(),"Tahoe",la)&&la.phase=="ready");
   CHECK(load_fresh_install_state(root.string(),"Tahoe-2",lb)&&lb.phase=="installing");
   // Failed-job progress persists (phase/error/stage/hint/times).
   FreshInstallState f;f.origin="fresh";f.phase="failed";
   f.settings.username="carol";f.os_kind="goldengate";
   f.stage_index=6;f.stage_name="offline-provisioning";
   f.current_activity="Creating account";f.last_error="ACCOUNT_RC:2\nno Data";
   f.resume_hint=install_resume_hint("goldengate","offline-provisioning");
   f.started_at=1000;f.stage_started_at=2000;
   CHECK(save_fresh_install_state(root.string(),"GoldenGate-9",f,e));
   FreshInstallState lf;
   CHECK(load_fresh_install_state(root.string(),"GoldenGate-9",lf));
   CHECK(lf.phase=="failed"&&lf.os_kind=="goldengate"&&lf.stage_index==6);
   CHECK(lf.stage_name=="offline-provisioning"&&lf.started_at==1000);
   CHECK(lf.stage_started_at==2000&&!lf.resume_hint.empty());
   CHECK(lf.last_error.find("ACCOUNT_RC:2")!=std::string::npos);
   CHECK(lf.last_error.find('\n')==std::string::npos);
 }
 { // Install progress contract: 10-stage normalization, measured
   // percent only, v1 guessed percent discarded, kit freshness,
   // host-resource sizing with another VM running.
   using namespace lsm::runtime;
   CHECK(normalize_install_stage("assembly").index==5);
   CHECK(normalize_install_stage("recovery").index==4);
   CHECK(normalize_install_stage("offline-provisioning").index==6);
   CHECK(normalize_install_stage("done").index==10);
   CHECK(normalize_install_stage("bogus").index==0);
   auto v2=parse_install_progress_line(
       "LSM_PROGRESS2 stage=assembly bytes_done=50 bytes_total=200 "
       "input_locked=1 qemu_visible=1 activity=Assembling now");
   CHECK(v2.valid&&v2.stage.index==5&&v2.bytes_done==50);
   CHECK(v2.bytes_total==200&&v2.input_locked&&v2.qemu_visible);
   CHECK(v2.current_activity=="Assembling now");
   auto v1=parse_install_progress_line("LSM_PROGRESS 87 assembly Guessed");
   CHECK(v1.valid&&v1.stage.index==5&&v1.bytes_total==0);
   CHECK(measured_stage_percent(5,50,200)==25);
   CHECK(measured_stage_percent(5,50,0)==-1);
   CHECK(measured_stage_percent(10,0,0)==100);
   CHECK(!parse_install_progress_line("hello").valid);
   auto unlock=parse_install_progress_line(
       "LSM_PROGRESS2 input_locked=0 qemu_visible=0 activity=stopped");
   CHECK(unlock.valid&&unlock.stage.index==0&&!unlock.input_locked);
   auto stale=evaluate_kit_manifest("",87377838080ull,1765500000);
   CHECK(!stale.fresh&&stale.protocol==0&&!stale.resume_hint.empty());
   std::string manifest="{\"kit_protocol\":3,"
       "\"account_before_unmount\":true,\"image_size\":100,"
       "\"image_mtime\":1000,\"hao_runtime_commit\":"
       "\"d25585f7d4ad1215953fc0ee2fe9876c339e5944\"}";
   CHECK(evaluate_kit_manifest(manifest,100,1000).fresh);
   CHECK(evaluate_kit_manifest(manifest,100,1000).hao_runtime_commit==
       "d25585f7d4ad1215953fc0ee2fe9876c339e5944");
   // No recorded hao-runtime commit: stale (freshness unverifiable).
   CHECK(!evaluate_kit_manifest(
       "{\"kit_protocol\":3,\"account_before_unmount\":true}",
       100,1000).fresh);
   CHECK(!evaluate_kit_manifest(manifest,101,1000).fresh);
   CHECK(!evaluate_kit_manifest(
       "{\"kit_protocol\":2,\"account_before_unmount\":true}",100,1000).fresh);
   // Arch-class host (80 threads/64GiB) with Tahoe running 6/12GiB.
   auto res=choose_install_resources(80,65536,6,12288);
   CHECK(res.cpus==16&&res.memory_mib==24576);
   auto small=choose_install_resources(8,16384,0,0);
   CHECK(small.cpus==6&&small.memory_mib==8192);
   auto tiny=choose_install_resources(4,8192,2,4096);
   CHECK(tiny.cpus>=2&&tiny.memory_mib>=4096);
 }
 { // Per-VM shared folders: config isolation, validation, WebDAV.
   using namespace lsm::runtime;
   auto docs=root/"My Docs";fs::create_directories(docs);
   {std::ofstream(docs/"hello.txt")<<"shared-hello";}
   auto pics=root/"pics";fs::create_directories(pics);
   std::vector<SharedFolder> tahoe,gg;SharedFolder added;std::string err;
   CHECK(add_shared_folder(tahoe,root.string(),docs.string(),false,added,err));
   CHECK(added.name=="My-Docs"&&added.exists);
   CHECK(add_shared_folder(gg,root.string(),pics.string(),true,added,err));
   CHECK(save_shared_folders(root.string(),"Tahoe",tahoe,err));
   CHECK(save_shared_folders(root.string(),"GoldenGate",gg,err));
   auto lt=load_shared_folders(root.string(),"Tahoe");
   auto lg=load_shared_folders(root.string(),"GoldenGate");
   CHECK(lt.size()==1&&lt[0].host_path==fs::canonical(docs).string());
   CHECK(lg.size()==1&&lg[0].read_only);
   CHECK(lt[0].name!=lg[0].name);
   // Duplicate path updates read-only instead of duplicating.
   CHECK(add_shared_folder(tahoe,root.string(),docs.string(),true,added,err));
   CHECK(tahoe.size()==1&&tahoe[0].read_only);
   CHECK(add_shared_folder(tahoe,root.string(),docs.string(),false,added,err));
   // Rejections: relative, missing, root, VM storage.
   std::string canon;
   CHECK(!validate_shared_folder_path(root.string(),"relative",canon,err));
   CHECK(!validate_shared_folder_path(root.string(),(root/"nope").string(),canon,err));
   CHECK(!validate_shared_folder_path(root.string(),"/",canon,err));
   auto vms=root/"runtime"/"reims-ctl"/"vms";fs::create_directories(vms);
   CHECK(!validate_shared_folder_path(root.string(),vms.string(),canon,err));
   // Missing folder is reported, not dropped.
   auto gone=root/"gone";fs::create_directories(gone);
   std::vector<SharedFolder> gf;
   CHECK(add_shared_folder(gf,root.string(),gone.string(),false,added,err));
   fs::remove_all(gone);
   auto parsed=shared_folders_parse(shared_folders_serialize(gf));
   CHECK(parsed.size()==1&&!parsed[0].exists);
   CHECK(remove_shared_folder(gf,parsed[0].id)&&gf.empty());
   // Guest script installs a login LaunchAgent and mounts ~/Linux.
   std::string script=shared_folder_guest_script(
       "http://10.0.2.2:17422/token/");
   CHECK(script.find("com.lsm.shared-folders")!=std::string::npos);
   CHECK(script.find("mount_webdav")!=std::string::npos);
   CHECK(script.find("$HOME/Linux")!=std::string::npos);
   // WebDAV: per-VM tokens see only their own folders; read-only
   // shares refuse writes.
   WebDavServer dav(27423,"legacy-token");
   dav.set_shares("tahoe-token",{{"My-Docs",docs.string(),false}});
   dav.set_shares("gg-token",{{"pics",pics.string(),true}});
   std::string derr;CHECK(dav.start(derr));
   std::string root_listing=http_get(27423,"/tahoe-token/");
   CHECK(root_listing.find("My-Docs")!=std::string::npos);
   CHECK(root_listing.find("pics")==std::string::npos);
   std::string file=http_get(27423,"/tahoe-token/My-Docs/hello.txt");
   CHECK(file.find("hello.txt")!=std::string::npos);
   std::string denied=http_get(27423,"/gg-token/My-Docs/hello.txt");
   CHECK(denied.find("404")!=std::string::npos);
   std::string bad=http_get(27423,"/wrong-token/");
   CHECK(bad.find("403")!=std::string::npos);
   dav.stop();
 }
 fs::remove_all(root);
 if(failures){std::cerr<<failures<<" failures\n";return 1;}
 std::cout<<"lsm_linux_tests: all checks passed\n";return 0;
}
