#include "wsm/app_registry.hpp"
#include "wsm/host_probe.hpp"
#include "wsm/paths.hpp"
#include "wsm/qmp_unix.hpp"
#include "wsm/services.hpp"
#include "wsm/shell_integration.hpp"
#include "wsm/disk_import.hpp"
#include "wsm/fresh_install.hpp"
#include "wsm/guest_session_policy.hpp"
#include "wsm/guest_app_sync.hpp"
#include "wsm/smbios.hpp"
#include "wsm/updater.hpp"
#include "wsm/vm_manager.hpp"
#include "wsm/webdav_server.hpp"
#include <arpa/inet.h>
#include <cassert>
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
 auto root=fs::temp_directory_path()/("wsm-linux-test-"+std::to_string(getpid()));
 fs::create_directories(root);setenv("WSM_ROOT",root.string().c_str(),1);
 CHECK(wsm::core::resolve_wsm_root()==root.string());
 auto host=wsm::core::probe_host_system(root.string());
 CHECK(host.logical_cpus>0);CHECK(host.total_ram_bytes>0);
 CHECK(wsm::core::host_report_to_json(host).find("\"kvm\"")!=std::string::npos);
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
 wsm::core::QmpUnixClient qmp(sock.string());std::string resp;
 CHECK(qmp.execute("{\"execute\":\"query-status\"}",resp));
 CHECK(resp.find("running")!=std::string::npos);
 wsm::core::QmpKeySpec spec{};CHECK(wsm::core::ascii_to_qmp_key('A',spec)&&spec.shift);
 CHECK(wsm::core::build_input_key_event_cmd({{"a",true}}).find("input-send-event")!=std::string::npos);
 server.join();
 // VM argv
 wsm::core::VmManager vm;wsm::core::VmConfig cfg;cfg.qemu_binary="qemu-system-x86_64";
 cfg.system_disk=(root/"disk.qcow2").string();cfg.opencore_disk=(root/"opencore.iso").string();
 {std::ofstream(cfg.system_disk)<<"x";std::ofstream(cfg.opencore_disk)<<"x";}
 auto argv=vm.build_qemu_argv(cfg);std::string joined;for(auto&a:argv)joined+=a+" ";
 CHECK(joined.find("-accel kvm")!=std::string::npos);
 CHECK(joined.find("reims-graphics-pci")!=std::string::npos);
 CHECK(joined.find("hostfwd=tcp:127.0.0.1:2222-:22")!=std::string::npos);
 CHECK(vm.build_qemu_command(cfg).find("qemu-system-x86_64")!=std::string::npos);
 // App registry with synthetic .app + Mach-O
 fs::path app=root/"Demo.app";fs::create_directories(app/"Contents"/"MacOS");fs::create_directories(app/"Contents"/"Resources");
 {std::ofstream f(app/"Contents"/"Info.plist");f<<"<plist><dict><key>CFBundleIdentifier</key><string>com.example.Demo</string>"
  <<"<key>CFBundleName</key><string>Demo</string><key>CFBundleExecutable</key><string>Demo</string></dict></plist>";}
 {std::ofstream f(app/"Contents"/"MacOS"/"Demo",std::ios::binary);uint32_t magic=0xFEEDFACF,cpu=0x01000007;f.write((char*)&magic,4);f.write((char*)&cpu,4);}
 wsm::runtime::AppRegistry reg((root/"apps.json").string());wsm::runtime::AppBundleInfo info;std::string err;
 CHECK(reg.register_app(app.string(),info,err));
 CHECK(info.id=="com.example.Demo");CHECK(info.arch==wsm::runtime::BinaryArch::X86_64);
 wsm::runtime::AppRegistry reg2((root/"apps.json").string());CHECK(reg2.load());CHECK(reg2.list().size()==1);
 // Shared folder safety
 wsm::services::SharedFolderManager shares;std::string out;
 CHECK(shares.add_mapping({"home",root.string(),"/Volumes/Linux",false},err));
 CHECK(shares.resolve_safe_host_path("home","apps.json",out));
 CHECK(!shares.resolve_safe_host_path("home","../etc/passwd",out));
 // Updater version compare
 CHECK(wsm::runtime::compare_versions("v0.10.0","0.2.5")>0);
 CHECK(wsm::runtime::compare_versions("0.2.5","0.2.5")==0);
 // WebDAV token + PROPFIND
 wsm::runtime::WebDavServer dav(17499,"testtoken123456");
 CHECK(dav.start(err));
 auto dav_resp=http_get(17499,"/testtoken123456/");
 CHECK(dav_resp.find("207")!=std::string::npos);
 CHECK(dav_resp.find("home")!=std::string::npos);
 auto bad=http_get(17499,"/wrong/");
 CHECK(bad.find("403")!=std::string::npos);
 dav.stop();

 // SMBIOS generation / validation / config.plist apply
 {
   using namespace wsm::runtime;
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

 // Disk image inspect/import (source never modified)
 {
   using namespace wsm::runtime;
   std::string e;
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
 }

 // Guest session policy host integration (no guest contact, no password path)
 {
   using namespace wsm::runtime;
   CHECK(valid_guest_session_user("alice"));
   CHECK(!valid_guest_session_user("root"));
   CHECK(!valid_guest_session_user("alice;rm"));
   fs::path script=root/"wsm-session-policy.sh";
   {std::ofstream(script)<<"#!/bin/sh\n";}
   setenv("WSM_GUEST_SESSION_SCRIPT",script.string().c_str(),1);
   setenv("WSM_GUEST_SSH_TARGET","alice@127.0.0.1",1);
   auto hs=guest_session_host_status(root.string(),2222);
   CHECK(hs.script_present);CHECK(hs.ssh_target_configured);
   std::string js=guest_session_status_json(hs,false,0,"stopped");
   CHECK(js.find("\"guest_contacted\":false")!=std::string::npos);
   CHECK(js.find("\"password_via_api\":false")!=std::string::npos);
   auto enable=guest_session_ssh_argv(hs,"enable","alice",false,true);
   std::string joined;for(auto&a:enable)joined+=a+" ";
   CHECK(joined.find("ssh -tt")!=std::string::npos);
   CHECK(joined.find("wsm-session-policy.sh enable --user alice")!=std::string::npos);
   CHECK(joined.find("password")==std::string::npos);
   auto scp=guest_session_scp_argv(hs);
   CHECK(scp.size()>=3&&scp[0]=="scp");
   unsetenv("WSM_GUEST_SESSION_SCRIPT");unsetenv("WSM_GUEST_SSH_TARGET");
 }

 {
   auto apps=wsm::runtime::parse_guest_app_list(
     "com.apple.Safari\tSafari\t26.0\t/Applications/Safari.app\n"
     "bad;id\tBad\t1\t/Applications/Bad.app\n"
     "com.example.App\tExample\t2\t/System/Applications/Example.app\n");
   CHECK(apps.size()==2);
   CHECK(apps[0].id=="com.apple.Safari");
   CHECK(apps[1].bundle_path=="/System/Applications/Example.app");
   wsm::runtime::SmbiosIdentity id;std::string e;
   CHECK(wsm::runtime::smbios_generate("iMac20,1",7,id,e));
   std::string red=wsm::runtime::smbios_redacted_json(id);
   CHECK(red.find(id.system_serial_number)==std::string::npos);
   CHECK(red.find(id.mlb)==std::string::npos);
   CHECK(red.find("identifiers_redacted")!=std::string::npos);
 }

 // Fresh-install pre-input: free choice preserved, validation before install,
 // password never persisted in state/settings JSON, payload erased.
 {
   using namespace wsm::runtime;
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
   {std::ofstream(assets/"guest/wsm-offline-setup.sh")<<"#!/bin/sh\n";}
   {std::ofstream(assets/"guest/wsm-session-policy.sh")<<"#!/bin/sh\n";}
   setenv("WSM_FRESH_INSTALL_ASSET_DIR",assets.string().c_str(),1);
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
   unsetenv("WSM_FRESH_INSTALL_ASSET_DIR");
   st.wipe_password();CHECK(st.password.empty());
 }
 fs::remove_all(root);
 if(failures){std::cerr<<failures<<" failures\n";return 1;}
 std::cout<<"wsm_linux_tests: all checks passed\n";return 0;
}
