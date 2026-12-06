// WSM Linux daemon: Manager HTTP API + VM/QMP/guest-bridge/WebDAV ownership.
#include "wsm/app_registry.hpp"
#include "wsm/compositor.hpp"
#include "wsm/guest_bridge.hpp"
#include "wsm/host_probe.hpp"
#include "wsm/paths.hpp"
#include "wsm/provisioner.hpp"
#include "wsm/fresh_install.hpp"
#include "wsm/qmp_unix.hpp"
#include "wsm/services.hpp"
#include "wsm/shell_integration.hpp"
#include "wsm/disk_import.hpp"
#include "wsm/guest_session_policy.hpp"
#include "wsm/guest_app_sync.hpp"
#include "wsm/smbios.hpp"
#include "wsm/updater.hpp"
#include "wsm/version.hpp"
#include "wsm/vm_manager.hpp"
#include "wsm/webdav_server.hpp"
#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
#include <cctype>
#include <chrono>
#include <csignal>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <mutex>
#include <netinet/in.h>
#include <random>
#include <set>
#include <sstream>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>
namespace fs=std::filesystem;
namespace {
std::atomic<bool> g_stop{false};
void on_signal(int){g_stop=true;}
std::string esc(const std::string& s){std::string o;for(char c:s){if(c=='"'||c=='\\')o+='\\';if(c=='\n')o+="\\n";else if(c=='\r')o+="\\r";else o+=c;}return o;}
std::string ok_json(bool ok,const std::string& extra=""){return std::string("{\"ok\":")+(ok?"true":"false")+extra+"}";}
std::string err_json(const std::string& e){return "{\"ok\":false,\"error\":\""+esc(e)+"\"}";}
std::string read_file(const fs::path& p){std::ifstream f(p,std::ios::binary);return std::string(std::istreambuf_iterator<char>(f),std::istreambuf_iterator<char>());}
std::string url_decode(const std::string& s){std::string o;for(size_t i=0;i<s.size();++i){if(s[i]=='%'&&i+2<s.size()&&std::isxdigit((unsigned char)s[i+1])&&std::isxdigit((unsigned char)s[i+2])){o+=static_cast<char>(std::stoi(s.substr(i+1,2),nullptr,16));i+=2;}else if(s[i]=='+')o+=' ';else o+=s[i];}return o;}
std::string query_get(const std::string& q,const std::string& key){
 for(size_t s=0;s<=q.size();){auto e=q.find('&',s);std::string part=q.substr(s,e==std::string::npos?std::string::npos:e-s);auto eq=part.find('=');
  if(eq!=std::string::npos&&part.substr(0,eq)==key)return url_decode(part.substr(eq+1));if(e==std::string::npos)break;s=e+1;}return {};
}
bool send_all(int s,const std::string& d){size_t o=0;while(o<d.size()){ssize_t n=::send(s,d.data()+o,d.size()-o,MSG_NOSIGNAL);if(n<=0)return false;o+=static_cast<size_t>(n);}return true;}
std::string http_resp(int code,const std::string& body,const std::string& type="application/json; charset=utf-8"){
 std::ostringstream o;o<<"HTTP/1.1 "<<code<<" X\r\nContent-Length: "<<body.size()<<"\r\nContent-Type: "<<type
  <<"\r\nAccess-Control-Allow-Origin: http://127.0.0.1:17421\r\nAccess-Control-Allow-Methods: GET, POST, OPTIONS\r\nAccess-Control-Allow-Headers: Content-Type\r\nConnection: close\r\n\r\n"<<body;return o.str();
}
bool has_cmd(const char* n){const char*p=std::getenv("PATH");if(!p)return false;std::string s=p;size_t b=0;while(b<=s.size()){auto e=s.find(':',b);std::string d=s.substr(b,e==std::string::npos?std::string::npos:e-b);if(d.empty())d=".";if(::access((d+"/"+n).c_str(),X_OK)==0)return true;if(e==std::string::npos)break;b=e+1;}return false;}
int run_argv(const std::vector<std::string>& argv,std::string* out=nullptr){
 int pipefd[2]={-1,-1};if(out&&::pipe(pipefd)!=0)return 127;
 pid_t pid=::fork();if(pid<0)return 127;
 if(pid==0){if(out){::dup2(pipefd[1],STDOUT_FILENO);::dup2(pipefd[1],STDERR_FILENO);::close(pipefd[0]);::close(pipefd[1]);}
  std::vector<char*> a;for(auto&s:argv)a.push_back(const_cast<char*>(s.c_str()));a.push_back(nullptr);::execvp(a[0],a.data());::_exit(127);}
 if(out){::close(pipefd[1]);char buf[4096];ssize_t n;out->clear();while((n=::read(pipefd[0],buf,sizeof(buf)))>0)out->append(buf,static_cast<size_t>(n));::close(pipefd[0]);}
 int st=0;::waitpid(pid,&st,0);return WIFEXITED(st)?WEXITSTATUS(st):1;
}
void spawn_detached(const std::vector<std::string>& argv){
 pid_t pid=::fork();if(pid!=0)return;::setsid();pid_t p2=::fork();if(p2!=0)_exit(0);
 std::vector<char*> a;for(auto&s:argv)a.push_back(const_cast<char*>(s.c_str()));a.push_back(nullptr);::execvp(a[0],a.data());::_exit(127);
}
fs::path exe_dir(){char buf[4096]{};ssize_t n=::readlink("/proc/self/exe",buf,sizeof(buf)-1);if(n<=0)return fs::current_path();return fs::path(std::string(buf,static_cast<size_t>(n))).parent_path();}
std::string find_ui_dir(const std::string& root){
 std::vector<fs::path> c;
 if(const char*e=std::getenv("WSM_MANAGER_DIR");e&&*e)c.emplace_back(e);
 c.push_back(fs::path(root)/"ui");c.push_back(fs::path(root)/"share"/"wsm"/"manager");
 c.push_back(exe_dir()/".."/"share"/"wsm"/"manager");c.push_back(exe_dir()/".."/".."/"src"/"wsm-manager");
 c.push_back(fs::current_path()/"src"/"wsm-manager");c.push_back(fs::path(root)/"src"/"wsm-manager");
 for(auto&p:c){std::error_code ec;auto n=fs::weakly_canonical(p,ec);if(fs::exists(n/"index.html"))return n.string();}
 return (fs::path(root)/"ui").string();
}
std::string vm_state_name(wsm::core::VmState s){
 using namespace wsm::core;switch(s){case VmState::NotInstalled:return "not_installed";case VmState::Stopped:return "stopped";
 case VmState::Starting:return "starting";case VmState::Booting:return "booting";case VmState::WaitingForGuest:return "waiting_for_guest";
 case VmState::Ready:return "ready";case VmState::Paused:return "paused";case VmState::Stopping:return "stopping";case VmState::Crashed:return "crashed";}return "stopped";
}
struct Settings{
 uint32_t cpus=6,ram_mb=8192;std::string ui_scale="auto";bool idle_shutdown=false,auto_start=false;
 std::string display_mode="window"; // window=rootless apps, desktop=full macOS desktop
};
struct InstallJob{
 std::mutex mu;int job=0;bool running=false,done=false,ok=false,opens=true;int percent=0;std::string stage,file,error;
 std::vector<wsm::runtime::AppBundleInfo> apps;
};
struct Daemon{
 std::string root,ui_dir;
 wsm::core::VmManager vm;wsm::core::VmConfig cfg;
 wsm::runtime::Provisioner provisioner;wsm::runtime::Updater updater;wsm::runtime::AppRegistry apps;
 wsm::compositor::RootlessCompositor compositor;wsm::services::ClipboardBridge clipboard;wsm::services::WasapiAudioBridge audio;
 wsm::runtime::GuestBridge bridge;std::unique_ptr<wsm::runtime::WebDavServer> webdav;
 Settings settings;InstallJob install;std::atomic<int> next_job{1};
 std::set<std::string> attached_usb;std::mutex mu;
 std::chrono::steady_clock::time_point last_window_seen=std::chrono::steady_clock::now();
 explicit Daemon(std::string r):root(std::move(r)),ui_dir(find_ui_dir(root)),provisioner(root),updater(root),bridge(compositor,clipboard,audio){
   load_settings();build_cfg();
 }
 fs::path config_dir()const{return fs::path(root)/"runtime"/"config";}
 void load_settings(){
   std::ifstream f(config_dir()/"linux-settings.txt");std::string line;
   while(std::getline(f,line)){auto eq=line.find('=');if(eq==std::string::npos)continue;std::string k=line.substr(0,eq),v=line.substr(eq+1);
     try{if(k=="cpus")settings.cpus=std::stoul(v);else if(k=="ram_mb")settings.ram_mb=std::stoul(v);
     else if(k=="ui_scale")settings.ui_scale=v;else if(k=="idle_shutdown")settings.idle_shutdown=(v=="on");
     else if(k=="auto_start")settings.auto_start=(v=="on");
     else if(k=="display_mode"&&(v=="window"||v=="desktop"))settings.display_mode=v;}catch(...){}}
 }
 void save_settings(){
   std::error_code ec;fs::create_directories(config_dir(),ec);std::ofstream f(config_dir()/"linux-settings.txt",std::ios::trunc);
   f<<"cpus="<<settings.cpus<<"\nram_mb="<<settings.ram_mb<<"\nui_scale="<<settings.ui_scale
    <<"\nidle_shutdown="<<(settings.idle_shutdown?"on":"off")<<"\nauto_start="<<(settings.auto_start?"on":"off")
    <<"\ndisplay_mode="<<settings.display_mode<<"\n";
 }
 void build_cfg(){
   cfg=wsm::core::VmConfig{};cfg.vcpus=settings.cpus;cfg.ram_mb=settings.ram_mb;
   auto env=[&](const char* k,std::string& dst){const char*v=std::getenv(k);if(v&&*v)dst=v;};
   env("WSM_QEMU_BINARY",cfg.qemu_binary);env("WSM_SYSTEM_DISK",cfg.system_disk);env("WSM_OPENCORE_DISK",cfg.opencore_disk);
   env("WSM_OVMF_CODE",cfg.ovmf_code_path);env("WSM_OVMF_VARS",cfg.ovmf_vars_path);env("WSM_QMP_SOCKET",cfg.qmp_socket);
   env("WSM_DISPLAY",cfg.display_backend);env("WSM_AUDIO",cfg.audio_backend);
   if(const char*v=std::getenv("WSM_REIMS_VGPU"))cfg.enable_reims_vgpu=std::string(v)!="0";
   if(const char*v=std::getenv("WSM_HEADLESS"))cfg.headless=std::string(v)!="0";
   // Standard QEMU from PATH when the bundled custom QEMU is absent.
   if(!fs::exists(cfg.qemu_binary)&&has_cmd("qemu-system-x86_64"))cfg.qemu_binary="qemu-system-x86_64";
 }
 bool vm_exists()const{return fs::exists(cfg.system_disk);}
 std::string webdav_token(){
   fs::path p=config_dir()/"webdav-token.txt";std::string t=read_file(p);
   while(!t.empty()&&(t.back()=='\n'||t.back()=='\r'||t.back()==' '))t.pop_back();
   if(t.size()>=16)return t;
   std::random_device rd;std::ostringstream o;for(int i=0;i<4;++i)o<<std::hex<<rd();t=o.str();
   std::error_code ec;fs::create_directories(config_dir(),ec);std::ofstream f(p,std::ios::trunc);f<<t<<"\n";::chmod(p.c_str(),0600);return t;
 }
 void start_services(){
   std::error_code ec;fs::create_directories(fs::path(root)/"logs",ec);fs::create_directories(fs::path(root)/"fs"/"Applications",ec);
   apps.load();
   std::string err;
   if(std::getenv("DISPLAY")){if(!compositor.start({},err))std::cerr<<"[wsmd] compositor: "<<err<<"\n";}
   clipboard.start([this](const std::string& text){bridge.send_frame(wsm::proto::Channel::Clipboard,wsm::proto::MsgType::ClipboardData,text.data(),static_cast<uint32_t>(text.size()));});
   audio.initialize(48000,2);
   bridge.start("127.0.0.1",cfg.agent_port);
   webdav=std::make_unique<wsm::runtime::WebDavServer>(17422,webdav_token());
   if(fs::exists(config_dir()/"share-off"))webdav->set_enabled(false);
   if(!webdav->start(err))std::cerr<<"[wsmd] webdav: "<<err<<"\n";
 }
 std::string apps_json(){
   std::lock_guard<std::mutex> lk(mu);apps.load();return apps.to_json();
 }
 std::string icon_png(const std::string& id){
   wsm::runtime::AppBundleInfo info;{std::lock_guard<std::mutex> lk(mu);apps.load();if(!apps.find(id,info))return {};}
   fs::path out=fs::path(root)/"runtime"/"apps"/"icons"/(id+".png");
   if(!fs::exists(out)&&!info.icon_path.empty())wsm::runtime::convert_icns_to_ico(info.icon_path,out.string());
   return read_file(out);
 }
 void wake_vm_best_effort(){
   build_cfg();
   std::string resp;
   vm.send_qmp_command("{\"execute\":\"cont\"}",resp);
   vm.send_qmp_command("{\"execute\":\"system_wakeup\"}",resp);
   // reims-ctl only forwards SSH when configured at create/set time and has
   // no guest-agent forward option. Add both loopback forwards to the
   // running user-netdev through QMP; duplicates are harmless errors.
   auto hostfwd=[&](int host_port,int guest_port){
     std::string cmd="{\"execute\":\"human-monitor-command\",\"arguments\":{\"command-line\":\"hostfwd_add net0 tcp:127.0.0.1:"
       +std::to_string(host_port)+"-:"+std::to_string(guest_port)+"\"}}";
     vm.send_qmp_command(cmd,resp);
   };
   hostfwd(cfg.ssh_forward_port,22);
   hostfwd(cfg.agent_port,cfg.agent_port);
 }
 bool verify_guest_session(std::string& err){
   // A connected guest agent runs inside the logged-in Aqua session.
   if(bridge.is_connected())return true;
   auto hs=wsm::runtime::guest_session_host_status(root,cfg.ssh_forward_port);
   if(!hs.ssh_target_configured){
     err="macOS guest agent is not connected and WSM_GUEST_SSH_TARGET is not set; cannot verify a logged-in session before launch.";
     return false;
   }
   std::string user;
   if(const char*u=std::getenv("WSM_GUEST_USER");u&&*u)user=u;
   if(!user.empty()&&!wsm::runtime::valid_guest_session_user(user)){
     err="WSM_GUEST_USER is not a valid macOS user name.";return false;
   }
   std::string out;
   int rc=run_argv(wsm::runtime::guest_session_ssh_argv(hs,"verify-session",user,false,false),&out);
   if(rc==0)return true;
   err="macOS is not in a logged-in Finder session, so the app was not launched. "
       "Fresh installs configure this automatically; for an imported disk, finish login and run 'wsm guest-session enable' once. Guest check: "+out;
   return false;
 }
 bool launch_app(const std::string& id,std::string& err,std::string& hint){
   wsm::runtime::AppBundleInfo info;bool found=false;
   {std::lock_guard<std::mutex> lk(mu);apps.load();found=apps.find(id,info);}
   if(!found){err="App is not registered: "+id;return false;}
   wake_vm_best_effort();
   auto st=vm.status(bridge.is_connected());
   if(st.pid==0&&!bridge.is_connected()&&!std::getenv("WSM_GUEST_SSH_TARGET")){
     build_cfg();std::string start_err;
     if(!vm.start(cfg,start_err)){err=start_err;return false;}
     hint="macOS is starting; open the app again when it is ready.";
     return true;
   }
   if(bridge.is_connected()){
     std::string payload=info.id+"\n"+info.bundle_path;
     if(bridge.send_frame(wsm::proto::Channel::Control,wsm::proto::MsgType::LaunchApp,payload.data(),static_cast<uint32_t>(payload.size())))return true;
   }
   const char* target=std::getenv("WSM_GUEST_SSH_TARGET");
   if(target&&*target){
     if(!verify_guest_session(err))return false;
     std::vector<std::string> argv={"ssh","-o","BatchMode=yes","-o","ConnectTimeout=5","-p",std::to_string(cfg.ssh_forward_port)};
     if(const char*key=std::getenv("WSM_GUEST_SSH_KEY");key&&*key){argv.push_back("-i");argv.push_back(key);}
     argv.push_back(target);
     std::string remote=info.bundle_path.rfind("/",0)==0?("open '"+info.bundle_path+"'"):("open -b '"+info.id+"'");
     argv.push_back(remote);std::string out;int rc=run_argv(argv,&out);
     if(rc==0)return true;err="Guest SSH launch failed: "+out;return false;
   }
   err="macOS is running but the WSM guest agent is not connected and WSM_GUEST_SSH_TARGET is not set.";
   return false;
 }
 void install_async(const std::string& path,bool builtin){
   int job=next_job++;
   {std::lock_guard<std::mutex> lk(install.mu);install.job=job;install.running=true;install.done=false;install.ok=false;install.percent=5;
    install.stage="Getting ready";install.file=fs::path(path).filename().string();install.error.clear();install.apps.clear();install.opens=!builtin;}
   std::thread([this,path,builtin,job]{
     wsm::runtime::AppBundleInfo info;std::string err;bool ok=false;
     if(builtin){
       info.bundle_path=path;info.name=fs::path(path).stem().string();info.id=builtin_id_for_path(path);
       if(info.id.empty())info.id="local.builtin."+info.name;
       {std::lock_guard<std::mutex> lk(mu);apps.load();apps.upsert(info);ok=apps.save();}
       if(!ok)err="could not save app registry";
     }else{
       {std::lock_guard<std::mutex> lk(install.mu);install.percent=35;install.stage="Installing";}
       {std::lock_guard<std::mutex> lk(mu);apps.load();ok=apps.register_app(path,info,err);}
     }
     if(ok){
       std::string icon=(fs::path(root)/"runtime"/"apps"/"icons"/(info.id+".png")).string();
       if(!info.icon_path.empty())wsm::runtime::convert_icns_to_ico(info.icon_path,icon);
       std::string out;wsm::runtime::create_app_start_menu_shortcut(info.name,info.id,icon,out);
     }
     std::lock_guard<std::mutex> lk(install.mu);
     if(install.job==job){install.running=false;install.done=true;install.ok=ok;install.percent=100;install.stage=ok?"Done":"Failed";install.error=err;if(ok)install.apps={info};}
   }).detach();
 }
 std::string builtin_id_for_path(const std::string& path){
   std::string js=read_file(fs::path(ui_dir)/"app.js");
   auto p=js.find("path: \""+path+"\"");if(p==std::string::npos)return {};
   auto begin=js.rfind("{ id: \"",p);if(begin==std::string::npos)return {};
   begin+=7;auto end=js.find('"',begin);return end==std::string::npos?"":js.substr(begin,end-begin);
 }
 std::string install_status_json(){
   std::lock_guard<std::mutex> lk(install.mu);std::ostringstream o;
   o<<"{\"job\":"<<install.job<<",\"running\":"<<(install.running?"true":"false")<<",\"done\":"<<(install.done?"true":"false")
    <<",\"ok\":"<<(install.ok?"true":"false")<<",\"opens\":"<<(install.opens?"true":"false")<<",\"percent\":"<<install.percent
    <<",\"stage\":\""<<esc(install.stage)<<"\",\"file\":\""<<esc(install.file)<<"\",\"error\":\""<<esc(install.error)<<"\",\"apps\":[";
   for(size_t i=0;i<install.apps.size();++i){if(i)o<<',';o<<"{\"id\":\""<<esc(install.apps[i].id)<<"\",\"name\":\""<<esc(install.apps[i].name)<<"\"}";}
   o<<"]}";return o.str();
 }
 std::string pick_path(bool directory){
   std::string out;
   if(has_cmd("zenity")){
     std::vector<std::string> a={"zenity","--file-selection",directory?"--directory":"--title=Choose a Mac app"};
     if(run_argv(a,&out)==0){while(!out.empty()&&(out.back()=='\n'||out.back()=='\r'))out.pop_back();return out;}
   }
   if(has_cmd("kdialog")){
     std::vector<std::string> a={"kdialog",directory?"--getexistingdirectory":"--getopenfilename",core_home()};
     if(run_argv(a,&out)==0){while(!out.empty()&&(out.back()=='\n'||out.back()=='\r'))out.pop_back();return out;}
   }
   return {};
 }
 static std::string core_home(){return wsm::core::linux_home_dir();}
 std::string diagnostics(){
   std::error_code ec;fs::create_directories(fs::path(root)/"logs",ec);
   auto now=std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
   fs::path out=fs::path(root)/"logs"/("diagnostics-"+std::to_string(now)+".txt");
   std::ofstream f(out);auto host=wsm::core::probe_host_system(root);auto st=vm.status(bridge.is_connected());
   f<<"WSM Linux diagnostics\nversion="<<wsm::kWsmVersion<<"\nroot="<<root<<"\nui_dir="<<ui_dir<<"\n"
    <<wsm::core::host_report_to_json(host)<<"\nvm_state="<<vm_state_name(st.state)<<"\nvm_pid="<<st.pid
    <<"\nqmp_reachable="<<st.qmp_reachable<<"\nguest_connected="<<bridge.is_connected()
    <<"\nprovision="<<provisioner.to_json()<<"\nqemu_cmdline="<<vm.build_qemu_command(cfg)
    <<"\nqemu_log_tail:\n"<<vm.read_qemu_log_tail(50)<<"\n";
   return out.string();
 }
 std::string handle(const std::string& method,const std::string& path,const std::string& query,std::string body,int& code,std::string& type){
   code=200;type="application/json; charset=utf-8";
   auto file_resp=[&](const std::string& name,const std::string& ct){
     std::string data=read_file(fs::path(ui_dir)/name);type=ct;
     if(data.empty()){code=404;type="text/plain";return std::string("UI file not found: ")+name;}return data;
   };
   if(method=="OPTIONS"){code=204;return {};}
   if(method=="GET"&&(path=="/"||path=="/index.html"))return file_resp("index.html","text/html; charset=utf-8");
   if(method=="GET"&&(path=="/setup"||path=="/setup.html"))return file_resp("setup.html","text/html; charset=utf-8");
   if(method=="GET"&&path.rfind("/ui/",0)==0){
     std::string name=path.substr(4);
     if(name.find("..")!=std::string::npos||name.find('/')!=std::string::npos){code=400;return err_json("bad ui path");}
     std::string ext=fs::path(name).extension().string();
     std::string ct=ext==".css"?"text/css; charset=utf-8":ext==".js"?"application/javascript; charset=utf-8":ext==".png"?"image/png":"application/octet-stream";
     return file_resp(name,ct);
   }
   if(path=="/api/health")return "{\"status\":\"ok\",\"version\":\""+std::string(wsm::kWsmVersion)+"\",\"service\":\"wsmd\",\"platform\":\"linux\"}";
   if(path=="/api/system")return wsm::core::host_report_to_json(wsm::core::probe_host_system(root));
   if(path=="/api/system/storage"){
     std::ostringstream o;o<<"{\"drive\":\""<<esc(root)<<"\",\"bus\":\"unknown\",\"spinning\":false,\"slow\":false}";return o.str();
   }
   if(path=="/api/setup/plan"){
     auto p=provisioner.plan();std::ostringstream o;
     o<<"{\"reuse_installer\":"<<(p.reuse_installer?"true":"false")<<",\"whpx_ready\":"<<(p.whpx_ready?"true":"false")
      <<",\"kvm_ready\":"<<(p.whpx_ready?"true":"false")<<",\"macos_name\":\""<<esc(p.macos_name)<<"\",\"download_bytes\":"<<p.download_bytes
      <<",\"disk_needed_bytes\":"<<p.disk_needed_bytes<<",\"free_bytes\":"<<p.free_bytes<<",\"drive\":\""<<esc(p.drive)
      <<"\",\"drive_kind\":\"\",\"fast_drive\":\"\",\"fast_drive_kind\":\"\",\"fast_drive_free\":0,\"storage_path\":\""<<esc(root)
      <<"\",\"minutes\":"<<p.minutes<<"}";return o.str();
   }
   if(method=="POST"&&path=="/api/setup/storage"){
     if(provisioner.busy()||vm.status().pid){code=409;return err_json("Stop setup before changing its storage location.");}
     std::string selected=pick_path(true);
     if(selected.empty())return "{\"ok\":false,\"cancelled\":true,\"error\":\"No folder picker (zenity/kdialog) available or selection cancelled.\"}";
     std::string new_root=(fs::path(selected)/"WSM-Runtime").string();
     if(!wsm::core::save_wsm_root(new_root)){code=500;return err_json("could not save storage location");}
     return ok_json(true,",\"storage_path\":\""+esc(new_root)+"\",\"restart_required\":true");
   }
   if(path=="/api/setup/progress"||path=="/api/provision/status"){
     auto s=provisioner.snapshot();std::ostringstream o;
     o<<"{\"state\":\""<<wsm::runtime::prov_state_name(s.state)<<"\",\"percent\":"<<s.percent<<",\"title\":\""<<esc(s.title)
      <<"\",\"detail\":\""<<esc(s.detail)<<"\",\"error\":\""<<esc(s.error)<<"\",\"running\":"<<(provisioner.busy()?"true":"false")
      <<",\"vm_exists\":"<<(vm_exists()?"true":"false")<<",\"platform\":\"linux\"}";return o.str();
   }
   if(method=="POST"&&(path=="/api/setup/begin"||path=="/api/provision/start")){
     bool accepted=body.find("\"license_accepted\":true")!=std::string::npos||body.find("license_accepted=true")!=std::string::npos;
     wsm::runtime::FreshInstallSettings settings;std::string err;
     if(!wsm::runtime::parse_fresh_install_settings_json(body,settings,err)){code=400;return err_json(err);}
     bool ok=provisioner.begin(accepted,std::move(settings),err);
     // body holds the transient password; do not retain/log it.
     std::fill(body.begin(),body.end(),'\0');body.clear();body.shrink_to_fit();
     if(ok)return ok_json(true);code=400;return err_json(err);
   }
   if(method=="POST"&&path=="/api/setup/repair"){
     std::istringstream in(body);std::string vm_name="wsm-default";int port=2222;std::string v;int p=0;if(in>>v)vm_name=v;if(in>>p&&p>0&&p<65536)port=p;
     std::string err;if(provisioner.repair_first_boot(vm_name,port,err))return ok_json(true);code=400;return err_json(err);
   }
   if(path=="/api/vm/status"){
     auto st=vm.status(bridge.is_connected());std::ostringstream o;
     o<<"{\"state\":\""<<vm_state_name(st.state)<<"\",\"pid\":"<<st.pid<<",\"exit_code\":"<<st.last_exit_code
      <<",\"uptime_ms\":"<<st.uptime_ms<<",\"qmp_reachable\":"<<(st.qmp_reachable?"true":"false")
      <<",\"guest_connected\":"<<(bridge.is_connected()?"true":"false")<<",\"open_windows\":"<<compositor.list_windows().size()
      <<",\"last_error\":\""<<esc(st.last_error)<<"\",\"qemu_log_tail\":\""<<esc(vm.read_qemu_log_tail(25))
      <<"\",\"vcpus\":"<<settings.cpus<<",\"ram_mb\":"<<settings.ram_mb<<",\"working_set_mb\":0,\"platform\":\"linux\"}";return o.str();
   }
   if(path=="/api/vm/log"){type="text/plain; charset=utf-8";return vm.read_qemu_log_tail(200);}
   if(path=="/api/vm/cmdline"){type="text/plain; charset=utf-8";build_cfg();return vm.build_qemu_command(cfg);}
   if(method=="POST"&&path=="/api/vm/start"){
     std::string resp;if(vm.send_qmp_command("{\"execute\":\"cont\"}",resp))return ok_json(true);
     build_cfg();
     // reims-ctl VM present: desktop mode opens the full macOS desktop
     // window; window mode starts headless and apps appear rootless via
     // the guest bridge/compositor.
     if(fs::exists(cfg.system_disk)&&fs::exists(cfg.opencore_disk)){
       std::string ignored;provisioner.reims("set wsm-default --ssh-port "+std::to_string(cfg.ssh_forward_port),&ignored);
       std::string out;std::string args="start wsm-default";
       if(settings.display_mode=="window")args+=" --headless";
       int rc=provisioner.reims(args,&out);
       if(rc==0)return ok_json(true,",\"display_mode\":\""+settings.display_mode+"\"");
       if(rc!=127){code=409;return err_json("reims-ctl start failed: "+out);}
     }
     std::string err;if(vm.start(cfg,err))return ok_json(true);code=409;return err_json(err);
   }
   if(method=="POST"&&path=="/api/vm/sleep"){
     std::string resp;bool ok=vm.send_qmp_command("{\"execute\":\"stop\"}",resp);
     if(!ok){code=409;return err_json("QMP stop failed; macOS is not running through WSM.");}return ok_json(true);
   }
   if(method=="POST"&&path=="/api/vm/stop"){
     bool ok=vm.stop_graceful(15000);if(!ok){code=409;return err_json("could not stop macOS");}return ok_json(true);
   }
   if(method=="POST"&&path=="/api/vm/compact"){
     if(vm.status().pid){code=409;return err_json("Stop macOS before compacting its disk.");}
     if(!has_cmd("qemu-img")||!fs::exists(cfg.system_disk)){code=409;return err_json("qemu-img or macOS disk is missing.");}
     fs::path disk=cfg.system_disk;fs::path tmp=disk.string()+".compact.tmp";fs::path backup=disk.string()+".pre-compact";
     std::string out;int rc=run_argv({"qemu-img","convert","-O","qcow2",disk.string(),tmp.string()},&out);
     if(rc!=0){std::error_code ec;fs::remove(tmp,ec);code=500;return err_json("qemu-img convert failed: "+out);}
     rc=run_argv({"qemu-img","check",tmp.string()},&out);
     if(rc!=0){std::error_code ec;fs::remove(tmp,ec);code=500;return err_json("compacted disk check failed: "+out);}
     std::error_code ec;fs::rename(disk,backup,ec);if(ec){code=500;return err_json("could not back up original disk");}
     fs::rename(tmp,disk,ec);if(ec){fs::rename(backup,disk,ec);code=500;return err_json("could not install compacted disk; original restored");}
     return ok_json(true,",\"backup\":\""+esc(backup.string())+"\"");
   }

   if(method=="GET"&&path=="/api/guest-session/status"){
     auto st=vm.status(bridge.is_connected());
     auto hs=wsm::runtime::guest_session_host_status(root,cfg.ssh_forward_port);
     return wsm::runtime::guest_session_status_json(hs,bridge.is_connected(),st.pid,vm_state_name(st.state));
   }
   if(method=="POST"&&(path=="/api/guest-session/enable"||path=="/api/guest-session/disable")){
     // Deliberately no password/body handling here: enable/disable must run
     // interactively so sudo/account prompts stay inside macOS.
     code=409;
     return err_json(path.find("enable")!=std::string::npos
       ? "Fresh installs configure auto-login automatically. For an imported disk, run 'wsm guest-session enable' in a Linux terminal; it prompts inside macOS and passwords are not accepted by this API."
       : "Run 'wsm guest-session disable' in a Linux terminal. It restores the settings captured before enable; passwords are not accepted by this API.");
   }
   if(method=="POST"&&path=="/api/guest-session/verify"){
     std::string err;
     if(verify_guest_session(err))return ok_json(true,",\"session_ready\":true");
     code=409;return err_json(err);
   }
   if(path=="/api/windows"||path=="/api/stream/windows"){
     std::ostringstream o;o<<"[";bool first=true;
     for(auto&w:compositor.list_windows()){if(!first)o<<',';first=false;
       o<<"{\"window_id\":"<<w.window_id<<",\"pid\":"<<w.pid<<",\"title\":\""<<esc(w.title)<<"\",\"x\":"<<w.x<<",\"y\":"<<w.y
        <<",\"width\":"<<w.width<<",\"height\":"<<w.height<<",\"visible\":"<<(w.visible?"true":"false")
        <<",\"focused\":"<<(w.focused?"true":"false")<<",\"frames_presented\":"<<w.frames_presented<<"}";}
     o<<"]";return o.str();
   }
   if(method=="GET"&&path=="/api/apps")return apps_json();
   if(method=="GET"&&path=="/api/apps/icon"){
     std::string png=icon_png(query_get(query,"id"));type="image/png";
     if(png.empty()){code=404;type="text/plain";return {};}return png;
   }
   if(method=="POST"&&(path=="/api/apps/install"||path=="/api/apps/import")){
     if(body.empty()){code=400;return err_json("path is required");}
     install_async(body,false);std::lock_guard<std::mutex> lk(install.mu);return ok_json(true,",\"job\":"+std::to_string(install.job));
   }
   if(method=="POST"&&path=="/api/apps/add-builtin"){
     if(body.empty()){code=400;return err_json("path is required");}
     install_async(body,true);std::lock_guard<std::mutex> lk(install.mu);return ok_json(true,",\"job\":"+std::to_string(install.job));
   }
   if(path=="/api/apps/install/status")return install_status_json();
   if(method=="POST"&&path=="/api/apps/launch"){
     std::string err,hint;if(launch_app(body,err,hint))return ok_json(true,hint.empty()?"":",\"hint\":\""+esc(hint)+"\"");
     code=409;return err_json(err);
   }

   if(method=="POST"&&path=="/api/apps/sync-guest"){
     int synced=0;std::string err;bool ok=false;
     {std::lock_guard<std::mutex> lk(mu);ok=wsm::runtime::sync_guest_apps(apps,cfg.ssh_forward_port,synced,err);}
     if(!ok){code=409;return err_json(err);}
     return ok_json(true,",\"synced\":"+std::to_string(synced));
   }
   if(method=="POST"&&path=="/api/apps/remove"){
     bool ok=false;{std::lock_guard<std::mutex> lk(mu);apps.load();ok=apps.remove_app(body);}
     if(ok)wsm::runtime::remove_app_shortcuts("",body);
     return ok_json(ok);
   }
   if(method=="POST"&&path=="/api/dialog/pick-app"){
     std::string p=pick_path(false);
     if(p.empty())return "{\"ok\":false,\"cancelled\":true,\"error\":\"No file picker (zenity/kdialog) available or selection cancelled.\"}";
     return ok_json(true,",\"path\":\""+esc(p)+"\"");
   }
   if(path=="/api/settings/resources"){
     auto host=wsm::core::probe_host_system(root);
     if(method=="POST"){
       std::istringstream in(body);uint32_t cpus=0,ram=0;if(!(in>>cpus>>ram)||cpus<1||ram<1024){code=400;return err_json("expected '<cpus> <memory_mib>'");}
       settings.cpus=cpus;settings.ram_mb=ram;save_settings();build_cfg();
       {std::string o;provisioner.reims("set wsm-default --cpus "+std::to_string(cpus)+" --memory "+std::to_string(ram/1024)+"G",&o);}
       return ok_json(true,std::string(",\"restart_needed\":")+(vm.status().pid?"true":"false"));
     }
     std::ostringstream o;o<<"{\"cpus\":"<<settings.cpus<<",\"memory_mib\":"<<settings.ram_mb
       <<",\"host_cpus\":"<<host.logical_cpus<<",\"host_mib\":"<<host.total_ram_bytes/1048576
       <<",\"max_cpus\":"<<host.logical_cpus<<",\"max_mib\":"<<host.total_ram_bytes/1048576<<"}";return o.str();
   }
   if(path=="/api/settings/display-mode"){
     if(method=="POST"){
       std::string mode=body;
       while(!mode.empty()&&(mode.back()=='\n'||mode.back()=='\r'||mode.back()==' '))mode.pop_back();
       if(mode!="window"&&mode!="desktop"){code=400;return err_json("display mode must be window or desktop");}
       settings.display_mode=mode;save_settings();
       bool running=vm.status().pid!=0;
       return ok_json(true,",\"display_mode\":\""+mode+"\",\"applies\":\""+(running?"next-start":"immediately")+"\"");
     }
     return "{\"display_mode\":\""+settings.display_mode+"\",\"modes\":[\"window\",\"desktop\"]}";
   }
   if(path=="/api/settings/ui-scale"){
     if(method=="POST"){settings.ui_scale=body.empty()?"auto":body;save_settings();
       float scale=1.0f;try{if(settings.ui_scale!="auto")scale=std::stof(settings.ui_scale)/100.0f;}catch(...){}
       compositor.set_ui_scale(scale);return ok_json(true);}
     return "{\"setting\":\""+esc(settings.ui_scale)+"\",\"scale\":100}";
   }
   if(path=="/api/settings/idle-shutdown"){
     if(method=="POST"){settings.idle_shutdown=(body.find("on")!=std::string::npos);save_settings();return ok_json(true);}
     auto host=wsm::core::probe_host_system(root);
     return std::string("{\"enabled\":")+(settings.idle_shutdown?"true":"false")+",\"host_mib\":"+std::to_string(host.total_ram_bytes/1048576)+"}";
   }
   if(path=="/api/settings/auto-start"){
     if(method=="POST"){
       bool on=body.find("on")!=std::string::npos;settings.auto_start=on;save_settings();
       fs::path unit=fs::path(wsm::core::linux_xdg_dir("XDG_CONFIG_HOME",".config"))/"systemd"/"user"/"wsmd.service";
       std::error_code ec;fs::create_directories(unit.parent_path(),ec);
       std::ofstream f(unit,std::ios::trunc);
       f<<"[Unit]\nDescription=WSM Linux daemon\nAfter=graphical-session.target\n\n[Service]\nExecStart="<<(exe_dir()/"wsmd").string()
        <<"\nRestart=on-failure\nEnvironment=WSM_ROOT="<<root<<"\n\n[Install]\nWantedBy=default.target\n";f.close();
       if(has_cmd("systemctl"))run_argv({"systemctl","--user",on?"enable":"disable","wsmd.service"});
       return ok_json(true);
     }
     return std::string("{\"enabled\":")+(settings.auto_start?"true":"false")+"}";
   }
   if(path=="/api/update/status")return updater.state_json();
   if(method=="POST"&&path=="/api/update/check"){updater.check_async();return ok_json(true);}
   if(method=="POST"&&path=="/api/update/auto"){updater.set_automatic(body.find("on")!=std::string::npos);return ok_json(true);}
   if(method=="POST"&&path=="/api/update/install"){std::string err;updater.install(err);code=409;return err_json(err);}
   if(path=="/api/share"){
     if(method=="POST"){bool on=body.find("on")!=std::string::npos;std::error_code ec;
       if(on)fs::remove(config_dir()/"share-off",ec);else{fs::create_directories(config_dir(),ec);std::ofstream(config_dir()/"share-off")<<"off\n";}
       if(webdav)webdav->set_enabled(on);return ok_json(true,std::string(",\"enabled\":")+(on?"true":"false"));}
     return std::string("{\"enabled\":")+(webdav&&webdav->enabled()?"true":"false")+",\"mac_path\":\"~/Linux\",\"guest_url\":\""+(webdav?esc(webdav->guest_url()):"")+"\"}";
   }
   if(method=="POST"&&path=="/api/fs/open"){
     fs::path shared=fs::path(root)/"fs";std::error_code ec;fs::create_directories(shared,ec);
     if(has_cmd("xdg-open")){spawn_detached({"xdg-open",shared.string()});return ok_json(true);}
     code=409;return err_json("xdg-open is not available");
   }
   if(method=="POST"&&path=="/api/diagnostics/export"){
     std::string out=diagnostics();return ok_json(true,",\"path\":\""+esc(out)+"\"");
   }
   if(path=="/api/usb/devices"){
     std::ostringstream o;o<<"{\"ok\":true,\"devices\":[";bool first=true;std::error_code ec;
     for(auto&e:fs::directory_iterator("/sys/bus/usb/devices",ec)){
       std::string vendor=read_file(e.path()/"idVendor"),product=read_file(e.path()/"idProduct");
       std::string bus=read_file(e.path()/"busnum"),addr=read_file(e.path()/"devnum");
       if(vendor.empty()||product.empty()||bus.empty()||addr.empty())continue;
       try{
         unsigned v=std::stoul(vendor,nullptr,16),p=std::stoul(product,nullptr,16),b=std::stoul(bus),a=std::stoul(addr);
         if(v!=0x05ac)continue;
         std::string id=std::to_string(b)+"-"+std::to_string(a)+"-"+std::to_string(p);
         if(!first)o<<',';first=false;
         o<<"{\"bus\":"<<b<<",\"address\":"<<a<<",\"product\":"<<p<<",\"vendor\":"<<v
          <<",\"kind\":\"apple\",\"attached\":"<<(attached_usb.count(id)?"true":"false")<<"}";
       }catch(...){}
     }
     o<<"]}";return o.str();
   }
   if(method=="POST"&&(path=="/api/usb/attach"||path=="/api/usb/detach")){
     unsigned bus=0,addr=0,product=0,vendor=0x05ac;std::istringstream in(body);
     if(!(in>>bus>>addr>>product)){code=400;return err_json("expected '<bus> <address> <product> [vendor]'");}
     in>>vendor;bool attach=path=="/api/usb/attach";
     std::string qid="wsmusb_"+std::to_string(bus)+"_"+std::to_string(addr)+"_"+std::to_string(product);
     std::string id=std::to_string(bus)+"-"+std::to_string(addr)+"-"+std::to_string(product);
     std::string cmd=attach?
       "{\"execute\":\"device_add\",\"arguments\":{\"driver\":\"usb-host\",\"bus\":\"xhci.0\",\"id\":\""+qid+"\",\"hostbus\":"+std::to_string(bus)+",\"hostaddr\":"+std::to_string(addr)+",\"vendorid\":"+std::to_string(vendor)+",\"productid\":"+std::to_string(product)+"}}":
       "{\"execute\":\"device_del\",\"arguments\":{\"id\":\""+qid+"\"}}";
     std::string resp;bool ok=vm.send_qmp_command(cmd,resp);
     if(ok){if(attach)attached_usb.insert(id);else attached_usb.erase(id);return ok_json(true);}
     code=409;return err_json("USB QMP operation failed (macOS/QEMU not running, or device permission denied): "+resp);
   }
   if(method=="POST"&&path=="/api/compositor/test-window"){
     std::string err;if(!compositor.is_running()&&!compositor.start({},err)){code=409;return err_json(err);}
     wsm::proto::WindowDescriptor d{};d.window_id=0x57534d;d.bounds={100,100,640,400};d.visible=1;
     if(!compositor.create_or_update_window(d,"WSM Linux test window")){code=409;return err_json("could not create X11 window");}
     std::vector<uint8_t> px(640*400*4);for(size_t i=0;i<px.size();i+=4){px[i]=0x40;px[i+1]=0x80;px[i+2]=0xff;px[i+3]=0xff;}
     compositor.present_bgra_frame(d.window_id,640,400,640*4,px.data());return ok_json(true);
   }
   if(method=="POST"&&path=="/api/compositor/close-test"){compositor.destroy_window(0x57534d);return ok_json(true);}

   if(path=="/api/smbios/models")return wsm::runtime::smbios_models_json();
   if(path=="/api/smbios/generate"){
     std::string model=query_get(query,"model");if(model.empty())model="iMac20,1";
     std::string seed_s=query_get(query,"seed");
     wsm::runtime::SmbiosIdentity id;std::string err;
     uint64_t seed=0;try{seed=seed_s.empty()?0:std::stoull(seed_s);}catch(...){}
     if(!wsm::runtime::smbios_generate(model,seed,id,err)){code=400;return err_json(err);}
     return wsm::runtime::smbios_to_json(id);
   }
   if(path=="/api/smbios/show"){
     std::string cfg=query_get(query,"path");
     if(cfg.empty())cfg=root+"/runtime/reims-ctl/vms/wsm-default/EFI/OC/config.plist";
     wsm::runtime::SmbiosIdentity id;std::string err;
     if(!wsm::runtime::smbios_read_config(cfg,id,err)){code=404;return err_json(err);}
     return wsm::runtime::smbios_to_json(id);
   }
   if(method=="POST"&&path=="/api/smbios/apply"){
     // Body: key=value lines: path, model, seed, product, serial, mlb, uuid, rom, board_product.
     std::map<std::string,std::string> kv;std::istringstream is(body);std::string line;
     while(std::getline(is,line)){auto eq=line.find('=');if(eq!=std::string::npos)kv[line.substr(0,eq)]=line.substr(eq+1);}
     std::string cfg=kv.count("path")?kv["path"]:root+"/runtime/reims-ctl/vms/wsm-default/EFI/OC/config.plist";
     wsm::runtime::SmbiosIdentity id;std::string err;
     if(kv.count("model")){
       uint64_t seed=0;try{seed=kv.count("seed")?std::stoull(kv["seed"]):0;}catch(...){}
       if(!wsm::runtime::smbios_generate(kv["model"],seed,id,err)){code=400;return err_json(err);}
     }
     if(kv.count("product"))id.system_product_name=kv["product"];
     if(kv.count("serial"))id.system_serial_number=kv["serial"];
     if(kv.count("mlb"))id.mlb=kv["mlb"];
     if(kv.count("uuid"))id.system_uuid=kv["uuid"];
     if(kv.count("rom"))id.rom=kv["rom"];
     if(kv.count("board_product"))id.board_product=kv["board_product"];
     std::string backup;
     if(!wsm::runtime::smbios_apply_config(cfg,id,backup,err)){code=409;return err_json(err);}
     wsm::runtime::SmbiosIdentity back;wsm::runtime::smbios_read_config(cfg,back,err);
     return "{\"ok\":true,\"backup\":\""+esc(backup)+"\",\"smbios\":"+wsm::runtime::smbios_to_json(back)+"}";
   }

   if(path=="/api/smbios/esp-show"){
     std::string img=query_get(query,"path");
     if(img.empty())img=root+"/runtime/reims-ctl/vms/wsm-default/opencore.qcow2";
     wsm::runtime::SmbiosIdentity id;std::string err;
     if(!wsm::runtime::smbios_read_opencore_qcow2(img,id,err)){code=409;return err_json(err);}
     return wsm::runtime::smbios_redacted_json(id);
   }
   if(method=="POST"&&path=="/api/smbios/esp-apply"){
     std::map<std::string,std::string> kv;std::istringstream is(body);std::string line;
     while(std::getline(is,line)){auto eq=line.find('=');if(eq!=std::string::npos)kv[line.substr(0,eq)]=line.substr(eq+1);}
     if(kv["confirm"]!="apply"){code=400;return err_json("confirm=apply is required; this changes the SMBIOS identity at next boot");}
     std::string img=kv.count("path")?kv["path"]:root+"/runtime/reims-ctl/vms/wsm-default/opencore.qcow2";
     wsm::runtime::SmbiosIdentity id;std::string err;
     if(kv.count("model")){
       uint64_t seed=0;try{seed=kv.count("seed")?std::stoull(kv["seed"]):0;}catch(...){}
       if(!wsm::runtime::smbios_generate(kv["model"],seed,id,err)){code=400;return err_json(err);}
     }
     if(kv.count("product"))id.system_product_name=kv["product"];
     if(kv.count("serial"))id.system_serial_number=kv["serial"];
     if(kv.count("mlb"))id.mlb=kv["mlb"];
     if(kv.count("uuid"))id.system_uuid=kv["uuid"];
     if(kv.count("rom"))id.rom=kv["rom"];
     if(kv.count("board_product"))id.board_product=kv["board_product"];
     std::string backup;
     bool allow=kv["allow_running_replace"]=="true";
     if(!wsm::runtime::smbios_apply_opencore_qcow2(img,id,backup,err,allow)){code=409;return err_json(err);}
     wsm::runtime::SmbiosIdentity back;
     if(!wsm::runtime::smbios_read_opencore_qcow2(img,back,err)){code=500;return err_json(err);}
     return "{\"ok\":true,\"backup\":\""+esc(backup)+"\",\"smbios\":"+wsm::runtime::smbios_redacted_json(back)+"}";
   }
   if(path=="/api/reims/doctor"||path=="/api/reims/show"||path=="/api/reims/command"||path=="/api/reims/list"){
     std::string sub=path.substr(std::string("/api/reims/").size());
     std::string vm=query_get(query,"vm");if(vm.empty())vm="wsm-default";
     std::string args=sub=="doctor"||sub=="list"?sub:sub+" "+vm;
     std::string out;int rc=provisioner.reims(args,&out);
     if(rc==127){code=409;return err_json("reims-ctl is not installed; run packaging/linux/install-reims.sh");}
     return std::string("{\"ok\":")+(rc==0?"true":"false")+",\"exit_code\":"+std::to_string(rc)+",\"output\":\""+esc(out)+"\"}";
   }

   if(path=="/api/disk/inspect"){
     wsm::runtime::DiskImageInfo info;std::string err;
     if(!wsm::runtime::disk_inspect(query_get(query,"path"),info,err)){code=404;return err_json(err);}
     return wsm::runtime::disk_info_json(info);
   }
   if(method=="POST"&&path=="/api/disk/import"){
     std::map<std::string,std::string> kv;std::istringstream is(body);std::string line;
     while(std::getline(is,line)){auto eq=line.find('=');if(eq!=std::string::npos)kv[line.substr(0,eq)]=line.substr(eq+1);}
     std::string dest=kv.count("dest")?kv["dest"]:root+"/runtime/reims-ctl/vms/wsm-default/imported";
     std::string name=kv.count("name")?kv["name"]:"imported";
     auto mode=wsm::runtime::DiskImportMode::Auto;
     if(kv["mode"]=="system")mode=wsm::runtime::DiskImportMode::System;
     else if(kv["mode"]=="data")mode=wsm::runtime::DiskImportMode::Data;
     else if(kv["mode"]=="wrap-gpt")mode=wsm::runtime::DiskImportMode::WrapGpt;
     wsm::runtime::DiskImportResult res;std::string err;
     if(!wsm::runtime::disk_import(kv["path"],dest,name,mode,res,err)){code=409;return err_json(err);}
     return "{\"ok\":true,\"mode\":\""+res.mode_used+"\",\"output\":\""+esc(res.output_path)+"\",\"note\":\""+esc(res.note)+"\",\"info\":"+wsm::runtime::disk_info_json(res.info)+"}";
   }
   if(method=="POST"&&path=="/api/disk/resize"){
     std::map<std::string,std::string> kv;std::istringstream is(body);std::string line;
     while(std::getline(is,line)){auto eq=line.find('=');if(eq!=std::string::npos)kv[line.substr(0,eq)]=line.substr(eq+1);}
     uint64_t gib=std::strtoull(kv["size_gib"].c_str(),nullptr,10);
     std::string note,err;
     if(!wsm::runtime::disk_resize(kv["path"],gib*(1ull<<30),kv["allow_shrink"]=="1",note,err)){code=409;return err_json(err);}
     return "{\"ok\":true,\"note\":\""+esc(note)+"\"}";
   }
   if(path=="/api/stream/status")return std::string("{\"guest_connected\":")+(bridge.is_connected()?"true":"false")+",\"frames_received\":"+std::to_string(bridge.frames_received())+",\"events_sent\":"+std::to_string(bridge.events_sent())+"}";
   code=404;return err_json("unknown route: "+method+" "+path);
 }
 void idle_loop(){
   while(!g_stop){
     std::this_thread::sleep_for(std::chrono::seconds(10));
     if(!compositor.list_windows().empty())last_window_seen=std::chrono::steady_clock::now();
     if(settings.idle_shutdown&&vm.status().pid&&compositor.list_windows().empty()&&
        std::chrono::steady_clock::now()-last_window_seen>std::chrono::minutes(10)){
       vm.stop_graceful(15000);last_window_seen=std::chrono::steady_clock::now();
     }
   }
 }
};
void serve_client(Daemon& d,int s){
 timeval tv{15,0};setsockopt(s,SOL_SOCKET,SO_RCVTIMEO,&tv,sizeof(tv));
 std::string req;char buf[8192];size_t header_end=std::string::npos;
 while(req.size()<131072&&(header_end=req.find("\r\n\r\n"))==std::string::npos){
   ssize_t n=::recv(s,buf,sizeof(buf),0);if(n<=0){::close(s);return;}req.append(buf,static_cast<size_t>(n));
 }
 if(header_end==std::string::npos){send_all(s,http_resp(431,err_json("headers too large")));::close(s);return;}
 std::istringstream hs(req.substr(0,header_end));std::string method,raw,version;hs>>method>>raw>>version;
 size_t content_length=0;std::string line;
 while(std::getline(hs,line)){auto p=line.find(':');if(p==std::string::npos)continue;std::string k=line.substr(0,p);
   std::transform(k.begin(),k.end(),k.begin(),[](unsigned char c){return std::tolower(c);});
   if(k=="content-length"){try{content_length=std::stoull(line.substr(p+1));}catch(...){}}}
 std::string body=req.substr(header_end+4);
 while(body.size()<content_length){ssize_t n=::recv(s,buf,std::min(sizeof(buf),content_length-body.size()),0);if(n<=0)break;body.append(buf,static_cast<size_t>(n));}
 std::string path=raw,query;auto q=raw.find('?');if(q!=std::string::npos){path=raw.substr(0,q);query=raw.substr(q+1);}
 int code=200;std::string type;std::string resp=d.handle(method,path,query,body,code,type);
 send_all(s,http_resp(code,resp,type));::close(s);
}
} // namespace
int main(int argc,char** argv){
 std::signal(SIGINT,on_signal);std::signal(SIGTERM,on_signal);std::signal(SIGPIPE,SIG_IGN);
 std::string root=wsm::core::resolve_wsm_root();
 uint16_t port=17421;
 for(int i=1;i<argc;++i){std::string a=argv[i];if(a=="--root"&&i+1<argc)root=argv[++i];else if(a=="--port"&&i+1<argc)port=static_cast<uint16_t>(std::stoi(argv[++i]));}
 std::error_code ec;fs::create_directories(root,ec);
 Daemon daemon(root);daemon.start_services();
 int fd=::socket(AF_INET,SOCK_STREAM|SOCK_CLOEXEC,0);if(fd<0){std::perror("socket");return 1;}
 int one=1;setsockopt(fd,SOL_SOCKET,SO_REUSEADDR,&one,sizeof(one));
 sockaddr_in addr{};addr.sin_family=AF_INET;addr.sin_port=htons(port);addr.sin_addr.s_addr=htonl(INADDR_LOOPBACK);
 if(::bind(fd,reinterpret_cast<sockaddr*>(&addr),sizeof(addr))!=0||::listen(fd,64)!=0){std::perror("bind/listen 127.0.0.1:17421");return 1;}
 std::cout<<"[wsmd] WSM Linux daemon listening on http://127.0.0.1:"<<port<<" root="<<root<<" ui="<<daemon.ui_dir<<"\n"<<std::flush;
 std::thread idle([&]{daemon.idle_loop();});
 while(!g_stop){
   fd_set rf;FD_ZERO(&rf);FD_SET(fd,&rf);timeval tv{1,0};
   int r=::select(fd+1,&rf,nullptr,nullptr,&tv);if(r<=0)continue;
   int c=::accept(fd,nullptr,nullptr);if(c<0)continue;
   std::thread([&daemon,c]{serve_client(daemon,c);}).detach();
 }
 ::close(fd);if(idle.joinable())idle.join();
 return 0;
}
