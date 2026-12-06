// WSM Linux CLI / app launcher / manager launcher (argv0-selected).
#include "wsm/app_registry.hpp"
#include "wsm/compositor.hpp"
#include "wsm/host_probe.hpp"
#include "wsm/paths.hpp"
#include "wsm/qmp_unix.hpp"
#include "wsm/services.hpp"
#include "wsm/shell_integration.hpp"
#include "wsm/disk_import.hpp"
#include "wsm/smbios.hpp"
#include "wsm/version.hpp"
#include "wsm/vm_manager.hpp"
#include <arpa/inet.h>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>
namespace fs=std::filesystem;
namespace {
fs::path exe_dir(){char buf[4096]{};ssize_t n=::readlink("/proc/self/exe",buf,sizeof(buf)-1);if(n<=0)return fs::current_path();return fs::path(std::string(buf,static_cast<size_t>(n))).parent_path();}
std::string http_request(const std::string& method,const std::string& path,const std::string& body=""){
 int s=::socket(AF_INET,SOCK_STREAM,0);if(s<0)return {};
 timeval tv{5,0};setsockopt(s,SOL_SOCKET,SO_RCVTIMEO,&tv,sizeof(tv));setsockopt(s,SOL_SOCKET,SO_SNDTIMEO,&tv,sizeof(tv));
 sockaddr_in a{};a.sin_family=AF_INET;a.sin_port=htons(17421);a.sin_addr.s_addr=htonl(INADDR_LOOPBACK);
 if(::connect(s,reinterpret_cast<sockaddr*>(&a),sizeof(a))!=0){::close(s);return {};}
 std::string req=method+" "+path+" HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Length: "+std::to_string(body.size())+"\r\nConnection: close\r\n\r\n"+body;
 size_t off=0;while(off<req.size()){ssize_t n=::send(s,req.data()+off,req.size()-off,MSG_NOSIGNAL);if(n<=0){::close(s);return {};}off+=static_cast<size_t>(n);}
 std::string resp;char buf[8192];ssize_t n;while((n=::recv(s,buf,sizeof(buf),0))>0)resp.append(buf,static_cast<size_t>(n));::close(s);
 auto p=resp.find("\r\n\r\n");return p==std::string::npos?resp:resp.substr(p+4);
}
bool daemon_up(){return http_request("GET","/api/health").find("\"ok\"")!=std::string::npos||http_request("GET","/api/health").find("wsmd")!=std::string::npos;}
bool ensure_daemon(){
 if(daemon_up())return true;
 fs::path wsmd=exe_dir()/"wsmd";if(!fs::exists(wsmd))return false;
 pid_t pid=::fork();if(pid<0)return false;
 if(pid==0){::setsid();pid_t p2=::fork();if(p2!=0)_exit(0);
   std::string root=wsm::core::resolve_wsm_root();
   std::error_code ec;fs::create_directories(fs::path(root)/"logs",ec);
   int log=::open((fs::path(root)/"logs"/"wsmd.log").c_str(),O_WRONLY|O_CREAT|O_APPEND,0644);
   int dn=::open("/dev/null",O_RDONLY);if(dn>=0)::dup2(dn,STDIN_FILENO);
   if(log>=0){::dup2(log,STDOUT_FILENO);::dup2(log,STDERR_FILENO);}
   char* argv[]={const_cast<char*>(wsmd.c_str()),const_cast<char*>("--root"),const_cast<char*>(root.c_str()),nullptr};
   ::execv(argv[0],argv);_exit(127);}
 int st=0;::waitpid(pid,&st,0);
 for(int i=0;i<50;++i){if(daemon_up())return true;std::this_thread::sleep_for(std::chrono::milliseconds(100));}
 return false;
}
int spawn_wait(const std::vector<std::string>& argv){
 pid_t pid=::fork();if(pid<0)return 127;
 if(pid==0){std::vector<char*> a;for(auto&s:argv)a.push_back(const_cast<char*>(s.c_str()));a.push_back(nullptr);::execvp(a[0],a.data());::_exit(127);}
 int st=0;::waitpid(pid,&st,0);return WIFEXITED(st)?WEXITSTATUS(st):1;
}
void usage(){
 std::cout<<"WSM — macOS apps on Linux (CLI "<<wsm::kWsmVersion<<")\nUsage:\n"
  <<"  wsm doctor              Probe KVM, GPU, storage and host readiness\n"
  <<"  wsm vm-cmd              Print the configured QEMU/KVM command\n"
  <<"  wsm inspect <path>      Inspect a macOS .app bundle or Mach-O binary\n"
  <<"  wsm apps                List registered macOS applications\n"
  <<"  wsm import <path>       Import a macOS .app/.dmg/.pkg and create a .desktop entry\n"
  <<"  wsm open <path>         Handle a .dmg/.pkg/.app from the file manager\n"
  <<"  wsm launch <bundle_id>  Start WSM runtime and launch a registered macOS app\n"
  <<"  wsm register-shell      Register XDG .desktop/MIME handlers\n"
  <<"  wsm manager [--setup]   Start wsmd and open WSM Manager\n"
  <<"  wsm daemon              Run wsmd in the foreground\n"
  <<"  wsm qmp-status          Query QMP status\n"
  <<"  wsm qmp <json>...       Send raw QMP commands\n"
  <<"  wsm qmp-type <text>     Type ASCII text through QMP\n"
  <<"  wsm compositor-verify   Show a synthetic rootless X11/Xwayland window briefly\n"
  <<"  wsm audio-verify        Verify PipeWire/PulseAudio PCM output path\n"
  <<"  wsm bench               Measure X11 frame present latency\n"
  <<"  wsm reims <args...>     Run reims-ctl (doctor/create/start/show/command/...)\n"
  <<"  wsm smbios models       List SMBIOS models for generation\n"
  <<"  wsm smbios generate [--model iMac20,1] [--seed N]\n"
  <<"  wsm smbios show <config.plist>\n"
  <<"  wsm smbios set <config.plist> [--product X] [--serial X] [--mlb X] [--uuid X] [--rom HEX] [--board-product X]\n"
  <<"  wsm smbios apply <config.plist> --model iMac20,1 [--seed N]  Generate + apply (backup kept)\n"
  <<"  wsm disk inspect <image>  Detect format/partition table/filesystem\n"
  <<"  wsm disk import <image> [--name NAME] [--mode auto|system|data|wrap-gpt] [--dest DIR]\n"
  <<"  wsm disk resize <image> <size-gib> [--allow-shrink]\n"
  <<"  wsm display-mode [window|desktop]  Rootless app windows or full macOS desktop\n";
}
int manager(bool setup){
 if(!ensure_daemon()){std::cerr<<"wsmd could not be started\n";return 1;}
 std::string url=setup?"http://127.0.0.1:17421/setup":"http://127.0.0.1:17421/";
 if(!setup){
   std::string status=http_request("GET","/api/provision/status");
   if(status.find("\"vm_exists\":false")!=std::string::npos)url="http://127.0.0.1:17421/setup";
 }
 std::cout<<url<<"\n";
 if(::access("/usr/bin/xdg-open",X_OK)==0||true){
   pid_t pid=::fork();if(pid==0){::setsid();int dn=::open("/dev/null",O_RDWR);if(dn>=0){::dup2(dn,STDIN_FILENO);::dup2(dn,STDOUT_FILENO);::dup2(dn,STDERR_FILENO);}char* argv[]={const_cast<char*>("xdg-open"),const_cast<char*>(url.c_str()),nullptr};::execvp(argv[0],argv);_exit(127);}
 }
 return 0;
}
}
int main(int argc,char** argv){
 std::string prog=argc>0?fs::path(argv[0]).filename().string():"wsm";
 if(prog=="wsmlaunch"){
   if(argc<2){std::cerr<<"usage: wsmlaunch <bundle_id>\n";return 2;}
   if(!ensure_daemon()){std::cerr<<"wsmd could not be started\n";return 1;}
   std::string resp=http_request("POST","/api/apps/launch",argv[1]);std::cout<<resp<<"\n";
   return resp.find("\"ok\":true")!=std::string::npos?0:1;
 }
 if(prog=="WsmManager"||prog=="wsm-manager")return manager(argc>1&&std::string(argv[1])=="--setup");
 if(argc<2){usage();return 0;}
 std::string cmd=argv[1];
 if(cmd=="doctor"){
   auto report=wsm::core::probe_host_system(wsm::core::resolve_wsm_root());
   std::cout<<wsm::core::host_report_to_json(report)<<"\n";
   return report.kvm.accessible?0:1;
 }
 if(cmd=="vm-cmd"){wsm::core::VmManager vm;wsm::core::VmConfig cfg;
   if(!fs::exists(cfg.qemu_binary))cfg.qemu_binary="qemu-system-x86_64";
   std::cout<<vm.build_qemu_command(cfg)<<"\n";return 0;}
 if(cmd=="inspect"&&argc>=3){
   wsm::runtime::AppBundleInfo info;std::string err;
   if(!wsm::runtime::inspect_macos_app(argv[2],info,err)){std::cerr<<"Error: "<<err<<"\n";return 1;}
   std::cout<<"Name:       "<<info.name<<"\nBundle ID:  "<<info.id<<"\nVersion:    "<<info.version
            <<"\nMin macOS:  "<<info.min_macos<<"\nArch:       "<<wsm::runtime::arch_to_string(info.arch)
            <<"\nARM64 JIT:  "<<(info.requires_arm64_translation?"required":"native x86_64")
            <<"\nExecutable: "<<info.executable_path<<"\n";return 0;
 }
 if(cmd=="apps"){wsm::runtime::AppRegistry reg;reg.load();std::cout<<reg.to_json();return 0;}
 if((cmd=="import"||cmd=="open")&&argc>=3){
   wsm::runtime::AppRegistry reg;reg.load();wsm::runtime::AppBundleInfo info;std::string err;
   if(!reg.register_app(argv[2],info,err)){std::cerr<<"Import failed: "<<err<<"\n";return 1;}
   std::string icon=wsm::core::resolve_wsm_root()+"/runtime/apps/icons/"+info.id+".png";
   if(!info.icon_path.empty())wsm::runtime::convert_icns_to_ico(info.icon_path,icon);
   std::string desktop;wsm::runtime::create_app_start_menu_shortcut(info.name,info.id,icon,desktop);
   std::cout<<"Imported: "<<info.name<<" ("<<info.id<<") ["<<wsm::runtime::arch_to_string(info.arch)<<"]\nDesktop entry: "<<desktop<<"\n";return 0;
 }
 if(cmd=="launch"&&argc>=3){
   if(!ensure_daemon()){std::cerr<<"wsmd could not be started\n";return 1;}
   std::string resp=http_request("POST","/api/apps/launch",argv[2]);std::cout<<resp<<"\n";
   return resp.find("\"ok\":true")!=std::string::npos?0:1;
 }
 if(cmd=="register-shell"){
   std::string err;std::string exe=(exe_dir()/"wsm").string();
   if(!wsm::runtime::register_windows_shell_associations(exe,err)){std::cerr<<"Shell registration failed: "<<err<<"\n";return 1;}
   std::cout<<"Registered XDG desktop/MIME handlers for .dmg, .pkg and .app.\n";return 0;
 }
 if(cmd=="manager")return manager(argc>2&&std::string(argv[2])=="--setup");
 if(cmd=="daemon"){
   fs::path wsmd=exe_dir()/"wsmd";std::vector<std::string> a={wsmd.string()};
   for(int i=2;i<argc;++i)a.emplace_back(argv[i]);return spawn_wait(a);
 }
 if(cmd=="qmp-status"){
   wsm::core::QmpUnixClient qmp;std::string resp;
   if(!qmp.execute("{\"execute\":\"query-status\"}",resp)){std::cerr<<"QMP query failed: "<<resp<<"\n";return 1;}
   std::cout<<resp<<"\n";return 0;
 }
 if(cmd=="qmp"&&argc>=3){
   wsm::core::QmpUnixClient qmp;int rc=0;
   for(int i=2;i<argc;++i){std::string resp;bool ok=qmp.execute(argv[i],resp,5000);std::cout<<resp<<"\n";if(!ok)rc=1;}
   return rc;
 }
 if(cmd=="qmp-type"&&argc>=3){
   wsm::core::QmpUnixClient qmp;std::string text=argv[2];
   for(int i=3;i<argc;++i){text+=" ";text+=argv[i];}
   return qmp.type_ascii_text(text)?0:1;
 }
 if(cmd=="compositor-verify"||cmd=="bench"){
   wsm::compositor::RootlessCompositor comp;std::string err;
   if(!comp.start({},err)){std::cerr<<"Compositor failed: "<<err<<"\n";return 1;}
   if(cmd=="bench"){
     auto m=comp.benchmark_present(1280,720,60,false);
     std::cout<<"frames="<<m.frames<<" avg_us="<<m.avg_us<<" p50_us="<<m.p50_us<<" p99_us="<<m.p99_us<<" fps="<<m.fps<<"\n";
     return m.frames?0:1;
   }
   wsm::proto::WindowDescriptor d{};d.window_id=1;d.bounds={100,100,640,400};d.visible=1;
   if(!comp.create_or_update_window(d,"WSM Linux compositor verify")){std::cerr<<"window creation failed\n";return 1;}
   std::vector<uint8_t> px(640*400*4);for(size_t i=0;i<px.size();i+=4){px[i]=0x40;px[i+1]=0x80;px[i+2]=0xff;px[i+3]=0xff;}
   comp.present_bgra_frame(1,640,400,640*4,px.data());
   std::cout<<"rootless X11/Xwayland window presented\n";
   std::this_thread::sleep_for(std::chrono::seconds(2));return 0;
 }
 if(cmd=="audio-verify"){
   wsm::services::WasapiAudioBridge audio;
   if(!audio.initialize(48000,2)){std::cerr<<"No PipeWire/PulseAudio PCM tool (pw-cat/pacat) available\n";return 1;}
   std::vector<float> silence(4800*2,0.0f);bool ok=audio.write_float_pcm(silence.data(),4800);
   std::cout<<"audio device: "<<audio.device_name()<<" write="<<(ok?"ok":"failed")<<"\n";return ok?0:1;
 }

 if(cmd=="reims"){
   std::string root=wsm::core::resolve_wsm_root();
   std::vector<fs::path> cand={fs::path(root)/"cache"/"cargo"/"bin"/"reims-ctl",fs::path(root)/"bin"/"reims-ctl"};
   if(const char*home=std::getenv("HOME");home&&*home){cand.push_back(fs::path(home)/".cargo"/"bin"/"reims-ctl");cand.push_back(fs::path(home)/".local"/"bin"/"reims-ctl");}
   std::string ctl;
   for(auto&c:cand)if(::access(c.c_str(),X_OK)==0){ctl=c.string();break;}
   if(ctl.empty())ctl="reims-ctl";
   ::setenv("XDG_DATA_HOME",(root+"/runtime").c_str(),1);
   ::setenv("XDG_CACHE_HOME",(root+"/cache").c_str(),1);
   if(const char*home=std::getenv("HOME");home&&*home){
     std::string deps=std::string(home)+"/.local/opt/reims-deps/usr/lib";
     if(::access(deps.c_str(),F_OK)==0){
       const char*old=std::getenv("LD_LIBRARY_PATH");
       ::setenv("LD_LIBRARY_PATH",(deps+(old&&*old?":"+std::string(old):"")).c_str(),1);}}
   std::vector<std::string> a={ctl};
   if(argc<3)a.push_back("doctor");
   for(int i=2;i<argc;++i)a.emplace_back(argv[i]);
   return spawn_wait(a);
 }
 if(cmd=="smbios"){
   using namespace wsm::runtime;
   std::string sub=argc>=3?argv[2]:"";
   auto opt=[&](const char* name)->std::string{
     for(int i=3;i+1<argc;++i)if(std::string(argv[i])==name)return argv[i+1];
     return {};};
   if(sub=="models"){
     for(auto&m:smbios_models())std::cout<<m.product<<"\t"<<m.description<<"\n";
     return 0;
   }
   if(sub=="generate"){
     std::string model=opt("--model");if(model.empty())model="iMac20,1";
     std::string seed_s=opt("--seed");
     SmbiosIdentity id;std::string err;
     if(!smbios_generate(model,seed_s.empty()?0:std::stoull(seed_s),id,err)){
       std::cerr<<"Error: "<<err<<"\n";return 1;}
     std::cout<<smbios_to_json(id)<<"\n";return 0;
   }
   if(sub=="show"&&argc>=4){
     SmbiosIdentity id;std::string err;
     if(!smbios_read_config(argv[3],id,err)){std::cerr<<"Error: "<<err<<"\n";return 1;}
     std::cout<<smbios_to_json(id)<<"\n";return 0;
   }
   if((sub=="set"||sub=="apply")&&argc>=4){
     SmbiosIdentity id;std::string err;
     if(sub=="apply"){
       std::string model=opt("--model");if(model.empty())model="iMac20,1";
       std::string seed_s=opt("--seed");
       if(!smbios_generate(model,seed_s.empty()?0:std::stoull(seed_s),id,err)){
         std::cerr<<"Error: "<<err<<"\n";return 1;}
     }
     auto over=[&](const char* name,std::string& dst){
       std::string v=opt(name);if(!v.empty())dst=v;};
     over("--product",id.system_product_name);
     over("--serial",id.system_serial_number);
     over("--mlb",id.mlb);
     over("--uuid",id.system_uuid);
     over("--rom",id.rom);
     over("--board-product",id.board_product);
     std::string backup;
     if(!smbios_apply_config(argv[3],id,backup,err)){
       std::cerr<<"Error: "<<err<<"\n";return 1;}
     SmbiosIdentity back;
     smbios_read_config(argv[3],back,err);
     std::cout<<smbios_to_json(back)<<"\nBackup: "<<backup<<"\n";return 0;
   }
   std::cerr<<"usage: wsm smbios models|generate|show|set|apply ...\n";return 2;
 }

 if(cmd=="disk"){
   using namespace wsm::runtime;
   std::string sub=argc>=3?argv[2]:"";
   if(sub=="inspect"&&argc>=4){
     DiskImageInfo info;std::string err;
     if(!disk_inspect(argv[3],info,err)){std::cerr<<"Error: "<<err<<"\n";return 1;}
     std::cout<<disk_info_json(info)<<"\n";return 0;
   }
   if(sub=="import"&&argc>=4){
     auto opt=[&](const char* n)->std::string{
       for(int i=4;i+1<argc;++i)if(std::string(argv[i])==n)return argv[i+1];
       return {};};
     std::string root=wsm::core::resolve_wsm_root();
     std::string dest=opt("--dest");
     if(dest.empty())dest=root+"/runtime/reims-ctl/vms/wsm-default/imported";
     std::string name=opt("--name");if(name.empty())name="imported";
     std::string mode_s=opt("--mode");
     DiskImportMode mode=DiskImportMode::Auto;
     if(mode_s=="system")mode=DiskImportMode::System;
     else if(mode_s=="data")mode=DiskImportMode::Data;
     else if(mode_s=="wrap-gpt")mode=DiskImportMode::WrapGpt;
     else if(!mode_s.empty()&&mode_s!="auto"){
       std::cerr<<"Error: --mode must be auto|system|data|wrap-gpt\n";return 2;}
     DiskImportResult res;std::string err;
     if(!disk_import(argv[3],dest,name,mode,res,err)){
       std::cerr<<"Error: "<<err<<"\n";return 1;}
     std::cout<<disk_info_json(res.info)<<"\n";
     std::cout<<"Imported ("<<res.mode_used<<"): "<<res.output_path<<"\n"
              <<res.note<<"\nSource image unchanged.\n";
     return 0;
   }
   if(sub=="resize"&&argc>=5){
     bool allow=false;for(int i=5;i<argc;++i)if(std::string(argv[i])=="--allow-shrink")allow=true;
     uint64_t gib=std::strtoull(argv[4],nullptr,10);
     std::string note,err;
     if(!disk_resize(argv[3],gib*(1ull<<30),allow,note,err)){std::cerr<<"Error: "<<err<<"\n";return 1;}
     std::cout<<"Resized to "<<gib<<" GiB. "<<note<<"\n";return 0;
   }
   std::cerr<<"usage: wsm disk inspect|import|resize <image> ...\n";return 2;
 }

 if(cmd=="display-mode"){
   if(!ensure_daemon()){std::cerr<<"wsmd could not be started\n";return 1;}
   if(argc>=3){
     std::string mode=argv[2];
     if(mode!="window"&&mode!="desktop"){
       std::cerr<<"Error: display mode must be window or desktop\n";return 2;}
     std::string resp=http_request("POST","/api/settings/display-mode",mode);
     std::cout<<resp<<"\n";
     return resp.find("\"ok\":true")!=std::string::npos?0:1;
   }
   std::cout<<http_request("GET","/api/settings/display-mode")<<"\n";return 0;
 }
 usage();return cmd=="--help"||cmd=="-h"||cmd=="help"?0:2;
}
