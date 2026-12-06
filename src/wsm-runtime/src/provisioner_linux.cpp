#include "wsm/provisioner.hpp"
#include "wsm/host_probe.hpp"
#include <arpa/inet.h>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <netinet/in.h>
#include <sstream>
#include <sys/socket.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>
namespace wsm::runtime {
namespace fs=std::filesystem;
namespace {
std::string esc(const std::string& s){std::string o;for(char c:s){if(c=='"'||c=='\\')o+='\\';if(c=='\n')o+="\\n";else o+=c;}return o;}
bool executable(const fs::path& p){return ::access(p.c_str(),X_OK)==0;}
std::string find_in_path(const char* name){
 const char* path=std::getenv("PATH");if(!path)return {};std::string p=path;size_t s=0;
 while(s<=p.size()){auto e=p.find(':',s);std::string d=p.substr(s,e==std::string::npos?std::string::npos:e-s);if(d.empty())d=".";fs::path c=fs::path(d)/name;if(executable(c))return c.string();if(e==std::string::npos)break;s=e+1;}
 return {};
}
int run_capture(const std::vector<std::string>& argv,std::string& out,const std::string& root=""){
 int pipefd[2];if(::pipe(pipefd)!=0)return 127;pid_t pid=::fork();if(pid<0){::close(pipefd[0]);::close(pipefd[1]);return 127;}
 if(pid==0){if(!root.empty()){::setenv("XDG_DATA_HOME",(root+"/runtime").c_str(),1);::setenv("XDG_CACHE_HOME",(root+"/cache").c_str(),1);}
   // User-local dependency extraction (no sudo) for QEMU's libraries.
   if(const char* home=std::getenv("HOME");home&&*home){
     std::string deps=std::string(home)+"/.local/opt/reims-deps/usr/lib";
     if(::access(deps.c_str(),F_OK)==0){
       const char* old=std::getenv("LD_LIBRARY_PATH");
       ::setenv("LD_LIBRARY_PATH",(deps+(old&&*old?":"+std::string(old):"")).c_str(),1);}}
   ::dup2(pipefd[1],STDOUT_FILENO);::dup2(pipefd[1],STDERR_FILENO);int dn=::open("/dev/null",O_RDONLY);if(dn>=0)::dup2(dn,STDIN_FILENO);::close(pipefd[0]);::close(pipefd[1]);
   std::vector<char*> a;for(auto&s:argv)a.push_back(const_cast<char*>(s.c_str()));a.push_back(nullptr);::execvp(a[0],a.data());::_exit(127);}
 ::close(pipefd[1]);char buf[4096];ssize_t n;out.clear();while((n=::read(pipefd[0],buf,sizeof(buf)))>0){out.append(buf,static_cast<size_t>(n));if(out.size()>262144)out.erase(0,out.size()-262144);}
 ::close(pipefd[0]);int st=0;::waitpid(pid,&st,0);return WIFEXITED(st)?WEXITSTATUS(st):1;
}
bool tcp_open(uint16_t port){
 int s=::socket(AF_INET,SOCK_STREAM,0);if(s<0)return false;timeval tv{2,0};setsockopt(s,SOL_SOCKET,SO_RCVTIMEO,&tv,sizeof(tv));setsockopt(s,SOL_SOCKET,SO_SNDTIMEO,&tv,sizeof(tv));
 sockaddr_in a{};a.sin_family=AF_INET;a.sin_port=htons(port);a.sin_addr.s_addr=htonl(INADDR_LOOPBACK);
 bool ok=::connect(s,reinterpret_cast<sockaddr*>(&a),sizeof(a))==0;::close(s);return ok;
}
}
const char* prov_state_name(ProvState s){
 switch(s){case ProvState::Idle:return "idle";case ProvState::Preparing:return "preparing";case ProvState::Downloading:return "downloading";
 case ProvState::CreatingRuntime:return "creating";case ProvState::BootingRecovery:return "booting";case ProvState::PreparingDisk:return "preparing-disk";
 case ProvState::CopyingInstaller:return "copying";case ProvState::Installing:return "installing";case ProvState::FirstBoot:return "first-boot";
 case ProvState::Finishing:return "finishing";case ProvState::Ready:return "ready";case ProvState::Failed:return "failed";}return "idle";
}
Provisioner::Provisioner(std::string root):root_(std::move(root)){
 vm_dir_=root_+"/runtime/reims-ctl/vms/wsm-default";
 std::vector<fs::path> candidates={fs::path(root_)/"cache"/"cargo"/"bin"/"reims-ctl",fs::path(root_)/"runtime"/"reims-ctl"/"bin"/"reims-ctl",fs::path(root_)/"bin"/"reims-ctl"};
 if(const char* home=std::getenv("HOME");home&&*home){candidates.push_back(fs::path(home)/".cargo"/"bin"/"reims-ctl");candidates.push_back(fs::path(home)/".local"/"bin"/"reims-ctl");}
 for(auto&c:candidates)if(executable(c)){reims_ctl_=c.string();break;}
 if(reims_ctl_.empty())reims_ctl_=find_in_path("reims-ctl");
 qemu_img_=find_in_path("qemu-img");
 share_dir_=root_+"/fs";
 if(fs::exists(fs::path(vm_dir_)/"disk.qcow2")&&fs::exists(fs::path(vm_dir_)/"opencore.qcow2")){
   snap_.state=ProvState::Ready;snap_.percent=100;snap_.title="macOS is ready";
 }else{
   snap_.state=ProvState::Idle;snap_.title="macOS setup required";
   snap_.detail=reims_ctl_.empty()?"Linux reims-ctl runtime component is missing":"Ready to provision with reims-ctl";
 }
}
Provisioner::~Provisioner(){if(worker_.joinable())worker_.join();}
void Provisioner::log(const std::string& line) const {
 std::error_code ec;fs::create_directories(fs::path(root_)/"logs",ec);
 std::ofstream f(fs::path(root_)/"logs"/"provisioner.log",std::ios::app);f<<line<<"\n";
}
void Provisioner::set(ProvState s,double pct,const std::string& title,const std::string& detail){
 std::lock_guard<std::mutex> lk(mu_);snap_.state=s;snap_.percent=pct;snap_.title=title;snap_.detail=detail;if(s!=ProvState::Failed)snap_.error.clear();
}
void Provisioner::fail(const std::string& why){
 {std::lock_guard<std::mutex> lk(mu_);snap_.state=ProvState::Failed;snap_.error=why;snap_.title="macOS setup failed";snap_.detail=why;}
 log("FAIL: "+why);
}
ProvSnapshot Provisioner::snapshot() const {std::lock_guard<std::mutex> lk(mu_);return snap_;}
std::string Provisioner::to_json() const {
 auto s=snapshot();std::ostringstream o;
 o<<"{\"state\":\""<<prov_state_name(s.state)<<"\",\"percent\":"<<s.percent<<",\"title\":\""<<esc(s.title)
  <<"\",\"detail\":\""<<esc(s.detail)<<"\",\"error\":\""<<esc(s.error)<<"\",\"busy\":"<<(busy()?"true":"false")
  <<",\"platform\":\"linux\",\"reims_ctl\":\""<<esc(reims_ctl_)<<"\",\"vm_dir\":\""<<esc(vm_dir_)<<"\"}";
 return o.str();
}
uint64_t Provisioner::runtime_free_bytes() const {
 std::error_code ec;fs::create_directories(root_,ec);struct statvfs sv{};if(::statvfs(root_.c_str(),&sv)!=0)return 0;
 return static_cast<uint64_t>(sv.f_bavail)*sv.f_frsize;
}
uint64_t Provisioner::disk_bytes() const {std::error_code ec;auto s=fs::file_size(fs::path(vm_dir_)/"disk.qcow2",ec);return ec?0:s;}
ProvPlan Provisioner::plan() const {
 ProvPlan p;p.whpx_ready=core::probe_kvm().accessible;p.free_bytes=runtime_free_bytes();p.drive=root_;p.drive_kind="unknown";p.minutes=60;
 fs::path inst=fs::path(root_)/"runtime"/"reims-ctl"/"installers";std::error_code ec;
 if(fs::is_directory(inst,ec))for(auto&e:fs::directory_iterator(inst,ec)){
   std::string n=e.path().filename().string();
   if(n.find("-offline-installer.img")!=std::string::npos&&n.find(".part")==std::string::npos&&e.is_regular_file(ec)&&e.file_size(ec)>1000000000){
     p.reuse_installer=true;p.installer_path=e.path().string();break;
   }
 }
 p.download_bytes=p.reuse_installer?0:19700000000ull;
 p.disk_needed_bytes=140ull*1024*1024*1024;
 return p;
}
int Provisioner::reims(const std::string& args,std::string* out) const {
 if(reims_ctl_.empty())return 127;
 // Split on spaces: internal callers only pass fixed tokens/numbers.
 std::vector<std::string> argv={reims_ctl_};std::istringstream is(args);std::string tok;while(is>>tok)argv.push_back(tok);
 std::string captured;int rc=run_capture(argv,captured,root_);if(out)*out=captured;log("reims-ctl "+args+" -> "+std::to_string(rc)+"\n"+captured);return rc;
}
bool Provisioner::vm_running() const {return tcp_open(2222);}
bool Provisioner::begin(bool license_accepted,std::string& err){
 if(!license_accepted){err="Apple's license must be accepted before macOS can be installed.";return false;}
 if(running_.exchange(true)){err="macOS setup is already running";return false;}
 if(worker_.joinable())worker_.join();
 worker_=std::thread([this]{run();running_=false;});
 return true;
}
void Provisioner::run(){
 if(fs::exists(fs::path(vm_dir_)/"disk.qcow2")&&fs::exists(fs::path(vm_dir_)/"opencore.qcow2")){
   set(ProvState::Ready,100,"macOS is ready");return;
 }
 if(reims_ctl_.empty()){
   fail("Linux runtime components are missing: reims-ctl (with reims-vgpu QEMU, OpenCore/OVMF and prebuilt GPU assets) is not in this repository or on PATH. Run packaging/linux/install-reims.sh (clones steelbrain/reims-vgpu and runs scripts/install-ctl.sh), then retry. No macOS disk was created.");
   return;
 }
 auto host=core::probe_host_system(root_);
 if(!host.kvm.accessible){fail("KVM is not accessible (/dev/kvm): "+host.kvm.error_detail);return;}
 set(ProvState::Downloading,5,"Downloading macOS from Apple","reims-ctl is preparing the runtime");
 uint32_t cpus=6,ram=8192;core::compute_recommended_guest_resources(cpus,ram);
 std::string out;
 int rc=reims("create wsm-default --macos tahoe --memory "+std::to_string(ram/1024)+"G --cpus "+std::to_string(cpus)+" --ssh-port 2222",&out);
 if(rc!=0){fail("reims-ctl create failed (code "+std::to_string(rc)+"). See logs/provisioner.log.");return;}
 set(ProvState::BootingRecovery,70,"Starting macOS installer");
 rc=reims("start wsm-default",&out);
 if(rc!=0){fail("reims-ctl start failed (code "+std::to_string(rc)+"). See logs/provisioner.log.");return;}
 set(ProvState::Installing,80,"Installing macOS","Waiting for the guest SSH service");
 for(int i=0;i<720;++i){
   if(tcp_open(2222)){set(ProvState::Ready,100,"macOS is ready");return;}
   std::this_thread::sleep_for(std::chrono::seconds(10));
 }
 fail("macOS installation did not expose SSH within 2 hours. The disk and installer were preserved.");
}
bool Provisioner::repair_first_boot(const std::string& vm,int ssh_port,std::string& err){
 if(reims_ctl_.empty()){err="Linux reims-ctl runtime component is missing; first-boot repair cannot run.";return false;}
 if(running_.exchange(true)){err="setup already running";return false;}
 if(worker_.joinable())worker_.join();
 worker_=std::thread([this,vm,ssh_port]{
   set(ProvState::FirstBoot,90,"Checking macOS sign-in");
   std::string out;reims("start "+vm,&out);
   for(int i=0;i<60;++i){if(tcp_open(static_cast<uint16_t>(ssh_port))){set(ProvState::Ready,100,"macOS is ready");running_=false;return;}std::this_thread::sleep_for(std::chrono::seconds(5));}
   fail("Guest SSH did not become reachable; offline first-boot repair needs the full Recovery automation and a provisioned disk copy.");
   running_=false;
 });
 return true;
}
} // namespace wsm::runtime
