// WSM Linux CLI / app launcher / manager launcher (argv0-selected).
#include "wsm/app_registry.hpp"
#include "wsm/compositor.hpp"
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
#include <termios.h>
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

std::string json_esc(const std::string& s){std::string o;for(unsigned char c:s){if(c=='"'||c=='\\'){o+='\\';o+=c;}else if(c=='\n')o+="\\n";else if(c=='\r')o+="\\r";else if(c=='\t')o+="\\t";else if(c<0x20){char b[8];snprintf(b,sizeof(b),"\\u%04x",c);o+=b;}else o+=c;}return o;}
bool prompt_password(const char* label,std::string& out){
 if(!::isatty(STDIN_FILENO)){std::cerr<<"Error: password must be entered on a terminal; it is never accepted as an argument.\n";return false;}
 termios oldt{};if(::tcgetattr(STDIN_FILENO,&oldt)!=0)return false;
 termios t=oldt;t.c_lflag&=~ECHO;
 std::cerr<<label;::tcsetattr(STDIN_FILENO,TCSANOW,&t);
 std::getline(std::cin,out);
 ::tcsetattr(STDIN_FILENO,TCSANOW,&oldt);std::cerr<<"\n";
 return true;
}
void usage(){
 std::cout<<"Linux Subsystem for macOS — Like WSL — but for macOS apps (CLI "<<wsm::kWsmVersion<<")\nUsage:\n"
  <<"  wsm doctor              Probe KVM, GPU, storage and host readiness\n"
  <<"  wsm setup --username NAME [--display-name NAME] [--language ja-JP] [--region JP] [--keyboard ID] [--timezone Asia/Tokyo] [--accept-license]\n"
  <<"                          Fresh install with freely chosen settings; password is prompted on the TTY\n"
  <<"  wsm vm-cmd              Print the configured QEMU/KVM command\n"
  <<"  wsm inspect <path>      Inspect a macOS .app bundle or Mach-O binary\n"
  <<"  wsm apps                List registered macOS applications\n"
  <<"  wsm apps-sync           Discover guest macOS apps over SSH and create Linux .desktop shortcuts\n"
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
  <<"  wsm smbios esp-show <opencore.qcow2> [--show-identifiers]  Read EFI/OC/config.plist in ESP (redacted by default)\n"
  <<"  wsm smbios esp-apply <opencore.qcow2> --model iMac20,1 [--seed N] [--allow-running-replace]  Backup + verify + replace\n"
  <<"  wsm smbios esp-restore <opencore.qcow2> <backup.qcow2> [--allow-running-replace]\n"
  <<"  wsm disk inspect <image>  Detect format/partition table/filesystem\n"
  <<"  wsm disk import <image> [--name NAME] [--mode auto|system|data|wrap-gpt] [--dest DIR]\n"
  <<"  wsm disk resize <image> <size-gib> [--allow-shrink]\n"
  <<"  wsm display-mode [window|desktop]  Rootless app windows or full macOS desktop\n"
  <<"  wsm guest-session status|script  Show auto-login/keep-awake script and SSH route (host only)\n"
  <<"  wsm guest-session install-script  Copy the session-policy script into macOS over SSH\n"
  <<"  wsm guest-session enable [--user USER] [--replace-existing]  Interactive in macOS; password never leaves the guest prompt\n"
  <<"  wsm guest-session disable [--user USER]  Restore settings captured before enable\n"
  <<"  wsm guest-session verify [--user USER]  Check a logged-in Finder session over SSH\n"
  <<"  wsm guest-agent install  Copy + build + register the macOS guest agent over SSH (interactive sudo in guest)\n";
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

 if(cmd=="setup"){
   wsm::runtime::FreshInstallSettings settings;bool accepted=false;
   for(int i=2;i<argc;++i){
     std::string a=argv[i];auto need=[&](std::string& dst)->bool{
       if(i+1>=argc){std::cerr<<"Error: "<<a<<" requires a value\n";return false;}dst=argv[++i];return true;};
     if(a=="--username"){if(!need(settings.username))return 2;}
     else if(a=="--display-name"){if(!need(settings.display_name))return 2;}
     else if(a=="--language"){if(!need(settings.language))return 2;}
     else if(a=="--region"){if(!need(settings.region))return 2;}
     else if(a=="--keyboard"){if(!need(settings.keyboard))return 2;}
     else if(a=="--timezone"){if(!need(settings.timezone))return 2;}
     else if(a=="--accept-license")accepted=true;
     else if(a=="--password"){std::cerr<<"Error: --password is not accepted; the password is prompted on the terminal.\n";return 2;}
     else {std::cerr<<"Error: unknown setup argument: "<<a<<"\n";return 2;}
   }
   if(settings.display_name.empty())settings.display_name=settings.username;
   if(!accepted){
     std::cout<<"By continuing you agree to Apple's macOS Software License Agreement (https://www.apple.com/legal/sla/).\nType yes to accept: ";
     std::string answer;std::getline(std::cin,answer);accepted=(answer=="yes");
   }
   if(!accepted){std::cerr<<"Error: Apple's license must be accepted before macOS can be installed.\n";return 1;}
   std::string pw,pw2;
   if(!prompt_password("macOS account password: ",pw))return 1;
   if(!prompt_password("Confirm password: ",pw2)){std::fill(pw.begin(),pw.end(),'\0');return 1;}
   if(pw!=pw2){std::cerr<<"Error: passwords do not match.\n";
     std::fill(pw.begin(),pw.end(),'\0');std::fill(pw2.begin(),pw2.end(),'\0');return 2;}
   settings.password=pw;
   std::fill(pw.begin(),pw.end(),'\0');std::fill(pw2.begin(),pw2.end(),'\0');
   std::string err;
   if(!wsm::runtime::validate_fresh_install_settings(settings,err)){
     settings.wipe_password();std::cerr<<"Error: "<<err<<"\n";return 2;}
   if(!ensure_daemon()){settings.wipe_password();std::cerr<<"wsmd could not be started\n";return 1;}
   std::string body="{\"license_accepted\":true,\"username\":\""+json_esc(settings.username)
     +"\",\"display_name\":\""+json_esc(settings.display_name)
     +"\",\"password\":\""+json_esc(settings.password)
     +"\",\"language\":\""+json_esc(settings.language)
     +"\",\"region\":\""+json_esc(settings.region)
     +"\",\"keyboard\":\""+json_esc(settings.keyboard)
     +"\",\"timezone\":\""+json_esc(settings.timezone)+"\"}";
   settings.wipe_password();
   std::string resp=http_request("POST","/api/setup/begin",body);
   std::fill(body.begin(),body.end(),'\0');body.clear();body.shrink_to_fit();
   std::cout<<resp<<"\n";
   if(resp.find("\"ok\":true")==std::string::npos)return 1;
   std::cout<<"Setup started. Progress: wsm manager --setup\n";
   return 0;
 }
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
 if(cmd=="apps-sync"){
   wsm::runtime::AppRegistry reg;int synced=0;std::string err;
   if(!wsm::runtime::sync_guest_apps(reg,2222,synced,err)){
     std::cerr<<"Error: "<<err<<"\n";return 1;}
   std::cout<<"Synced "<<synced<<" macOS apps; Linux .desktop shortcuts created.\n";
   std::cout<<reg.to_json();return 0;
 }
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
   if(sub=="esp-show"&&argc>=4){
     SmbiosIdentity id;std::string err;
     if(!smbios_read_opencore_qcow2(argv[3],id,err)){
       std::cerr<<"Error: "<<err<<"\n";return 1;}
     bool show=false;
     for(int i=4;i<argc;++i)if(std::string(argv[i])=="--show-identifiers")show=true;
     std::cout<<(show?smbios_to_json(id):smbios_redacted_json(id))<<"\n";return 0;
   }
   if(sub=="esp-apply"&&argc>=4){
     SmbiosIdentity id;std::string err;
     std::string model=opt("--model");
     if(!model.empty()){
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
     bool allow=false;
     for(int i=4;i<argc;++i)if(std::string(argv[i])=="--allow-running-replace")allow=true;
     std::string backup;
     if(!smbios_apply_opencore_qcow2(argv[3],id,backup,err,allow)){
       std::cerr<<"Error: "<<err<<"\n";return 1;}
     SmbiosIdentity back;
     if(!smbios_read_opencore_qcow2(argv[3],back,err)){
       std::cerr<<"Error: "<<err<<"\n";return 1;}
     std::cout<<smbios_redacted_json(back)<<"\nBackup: "<<backup
              <<"\nRestore: wsm smbios esp-restore "<<argv[3]<<" "<<backup<<"\n";
     return 0;
   }
   if(sub=="esp-restore"&&argc>=5){
     bool allow=false;
     for(int i=5;i<argc;++i)if(std::string(argv[i])=="--allow-running-replace")allow=true;
     std::string pre,err;
     if(!smbios_restore_opencore_qcow2(argv[3],argv[4],pre,err,allow)){
       std::cerr<<"Error: "<<err<<"\n";return 1;}
     std::cout<<"Restored. Pre-restore backup: "<<pre<<"\n";return 0;
   }
   std::cerr<<"usage: wsm smbios models|generate|show|set|apply|esp-show|esp-apply|esp-restore ...\n";return 2;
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
     {std::string mark_err;
      if(!mark_imported_install(root,mark_err))
        std::cout<<"Note: imported-disk state not recorded: "<<mark_err<<"\n";}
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

 if(cmd=="guest-session"){
   using namespace wsm::runtime;
   std::string sub=argc>=3?argv[2]:"status";
   std::string user;bool replace=false;
   for(int i=3;i<argc;++i){
     std::string a=argv[i];
     if(a=="--user"&&i+1<argc)user=argv[++i];
     else if(a=="--replace-existing")replace=true;
     else {std::cerr<<"Error: unknown guest-session argument: "<<a<<"\n";return 2;}
   }
   if(!user.empty()&&!valid_guest_session_user(user)){
     std::cerr<<"Error: invalid macOS user name: "<<user<<"\n";return 2;}
   std::string root=wsm::core::resolve_wsm_root();
   auto st=guest_session_host_status(root,2222);
   if(sub=="script"){
     if(!st.script_present){std::cerr<<"Error: wsm-session-policy.sh was not found; reinstall WSM.\n";return 1;}
     std::cout<<st.script_path<<"\n";return 0;
   }
   if(sub=="status"){
     std::cout<<guest_session_status_json(st,false,0,"host-only")<<"\n";
     std::cout<<"Fresh installs configure auto-login automatically. For an imported disk, run: wsm guest-session enable"
              <<(user.empty()?"":" --user "+user)<<"\n";
     return st.script_present?0:1;
   }
   if(sub!="install-script"&&sub!="enable"&&sub!="disable"&&sub!="verify"&&sub!="remote-status"){
     std::cerr<<"usage: wsm guest-session status|script|install-script|enable|disable|verify|remote-status [--user USER] [--replace-existing]\n";return 2;}
   if(!st.script_present){std::cerr<<"Error: wsm-session-policy.sh was not found; reinstall WSM.\n";return 1;}
   if(!st.ssh_target_configured){
     std::cerr<<"Error: WSM_GUEST_SSH_TARGET is not set. Fresh installs set this up automatically; for an imported disk, enable SSH/Remote Login in the guest, "
                "set WSM_GUEST_SSH_TARGET=user@127.0.0.1 (and WSM_GUEST_SSH_KEY if needed), then retry. "
                "Alternatively copy "<<st.script_path<<" into macOS and run it there: "
                "sh wsm-session-policy.sh enable. The password is prompted for inside macOS only.\n";
     return 1;
   }
   {
     // Add loopback SSH/agent forwards to an already-running reims VM.
     wsm::core::QmpUnixClient qmp;std::string resp;
     auto hostfwd=[&](int host_port,int guest_port){
       qmp.execute("{\"execute\":\"human-monitor-command\",\"arguments\":{\"command-line\":\"hostfwd_add net0 tcp:127.0.0.1:"
         +std::to_string(host_port)+"-:"+std::to_string(guest_port)+"\"}}",resp,1500);
     };
     hostfwd(2222,22);hostfwd(4445,4445);
   }
   auto install_script=[&]{
     int rc=spawn_wait(guest_session_mkdir_argv(st));
     if(rc!=0)return rc;
     return spawn_wait(guest_session_scp_argv(st));
   };
   if(sub=="install-script"){
     int rc=install_script();
     if(rc==0)std::cout<<"Installed "<<st.remote_script_path<<" in macOS.\n";
     return rc;
   }
   // Always refresh the guest copy first so enable/disable/verify use this build.
   int rc=install_script();
   if(rc!=0){std::cerr<<"Error: could not copy the session-policy script into macOS over SSH.\n";return rc;}
   std::string remote_cmd=sub=="verify"?"verify-session":sub=="remote-status"?"status":sub;
   bool interactive=(sub=="enable"||sub=="disable");
   return spawn_wait(guest_session_ssh_argv(st,remote_cmd,user,replace,interactive));
 }

 if(cmd=="guest-agent"){
   std::string sub=argc>=3?argv[2]:"";
   if(sub!="install"){
     std::cerr<<"usage: wsm guest-agent install\n";return 2;}
   const char* target=std::getenv("WSM_GUEST_SSH_TARGET");
   if(!target||!*target){
     std::cerr<<"Error: WSM_GUEST_SSH_TARGET is not set. Fresh installs install the guest agent automatically; for an imported disk, enable Remote Login, "
                "set WSM_GUEST_SSH_TARGET=user@127.0.0.1, then retry.\n";return 1;}
   std::string root=wsm::core::resolve_wsm_root();
   std::vector<fs::path> cand={
     exe_dir()/".."/"share"/"wsm"/"guest-agent",
     fs::path(root)/"share"/"wsm"/"guest-agent",
     fs::path(root)/"src"/"wsm-guest-agent",
     exe_dir()/".."/".."/"src"/"wsm-guest-agent",
     fs::current_path()/"src"/"wsm-guest-agent"};
   if(const char*home=std::getenv("HOME");home&&*home)
     cand.push_back(fs::path(home)/".local"/"share"/"wsm"/"guest-agent");
   fs::path dir;
   for(auto&c:cand){std::error_code ec;auto n=fs::weakly_canonical(c,ec);
     if(fs::exists(n/"install-in-guest-linux.sh")){dir=n;break;}}
   if(dir.empty()){std::cerr<<"Error: guest-agent files not found; reinstall WSM.\n";return 1;}
   {
     wsm::core::QmpUnixClient qmp;std::string resp;
     auto hostfwd=[&](int hp,int gp){
       qmp.execute("{\"execute\":\"human-monitor-command\",\"arguments\":{\"command-line\":\"hostfwd_add net0 tcp:127.0.0.1:"
         +std::to_string(hp)+"-:"+std::to_string(gp)+"\"}}",resp,1500);};
     hostfwd(2222,22);hostfwd(4445,4445);
   }
   std::vector<std::string> ssh={"ssh","-o","BatchMode=yes","-o","ConnectTimeout=5","-p","2222"};
   std::vector<std::string> scp={"scp","-r","-o","BatchMode=yes","-o","ConnectTimeout=5","-P","2222"};
   if(const char*key=std::getenv("WSM_GUEST_SSH_KEY");key&&*key){
     ssh.push_back("-i");ssh.push_back(key);scp.push_back("-i");scp.push_back(key);}
   auto mkdir=ssh;mkdir.push_back(target);mkdir.push_back("mkdir -p ~/.local/share/wsm/guest-agent");
   int rc=spawn_wait(mkdir);if(rc!=0)return rc;
   // Copy individual files so the session-policy script rides along.
   for(const char* f:{"wsm_guest_agent.m","com.wsm.guestagent.plist","install-in-guest-linux.sh","wsm-session-policy.sh"}){
     fs::path src=dir/f;
     if(!fs::exists(src)&&std::string(f)=="wsm-session-policy.sh")
       src=dir/".."/"wsm-guest"/"agent"/f;
     if(!fs::exists(src))continue;
     auto cp=scp;cp.push_back(src.string());
     cp.push_back(std::string(target)+":.local/share/wsm/guest-agent/");
     rc=spawn_wait(cp);if(rc!=0)return rc;
   }
   std::vector<std::string> run={"ssh","-tt","-o","ConnectTimeout=5","-p","2222"};
   if(const char*key=std::getenv("WSM_GUEST_SSH_KEY");key&&*key){
     run.push_back("-i");run.push_back(key);}
   run.push_back(target);
   run.push_back("sh ~/.local/share/wsm/guest-agent/install-in-guest-linux.sh");
   return spawn_wait(run);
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
