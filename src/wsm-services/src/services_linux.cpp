#include "wsm/services.hpp"
#include <atomic>
#include <chrono>
#include <csignal>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <mutex>
#include <string>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>
namespace wsm::services {
namespace {
bool has_cmd(const char* n){std::string p=std::getenv("PATH")?std::getenv("PATH"):"";size_t s=0;while(s<=p.size()){auto e=p.find(':',s);std::string d=p.substr(s,e==std::string::npos?std::string::npos:e-s);if(d.empty())d=".";if(::access((d+"/"+n).c_str(),X_OK)==0)return true;if(e==std::string::npos)break;s=e+1;}return false;}
bool run_stdin(const std::vector<std::string>& argv,const std::string& input){
 int pipefd[2];if(::pipe(pipefd)!=0)return false;pid_t pid=::fork();if(pid<0){::close(pipefd[0]);::close(pipefd[1]);return false;}
 if(pid==0){::dup2(pipefd[0],STDIN_FILENO);::close(pipefd[0]);::close(pipefd[1]);std::vector<char*> a;for(auto&s:argv)a.push_back(const_cast<char*>(s.c_str()));a.push_back(nullptr);::execvp(a[0],a.data());::_exit(127);}
 ::close(pipefd[0]);size_t off=0;while(off<input.size()){ssize_t n=::write(pipefd[1],input.data()+off,input.size()-off);if(n<=0)break;off+=static_cast<size_t>(n);}::close(pipefd[1]);
 int st=0;::waitpid(pid,&st,0);return WIFEXITED(st)&&WEXITSTATUS(st)==0;
}
bool run_capture(const std::vector<std::string>& argv,std::string& out){
 int pipefd[2];if(::pipe(pipefd)!=0)return false;pid_t pid=::fork();if(pid<0){::close(pipefd[0]);::close(pipefd[1]);return false;}
 if(pid==0){::dup2(pipefd[1],STDOUT_FILENO);::close(pipefd[0]);::close(pipefd[1]);std::vector<char*> a;for(auto&s:argv)a.push_back(const_cast<char*>(s.c_str()));a.push_back(nullptr);::execvp(a[0],a.data());::_exit(127);}
 ::close(pipefd[1]);char buf[4096];ssize_t n;out.clear();while((n=::read(pipefd[0],buf,sizeof(buf)))>0)out.append(buf,static_cast<size_t>(n));::close(pipefd[0]);
 int st=0;::waitpid(pid,&st,0);return WIFEXITED(st)&&WEXITSTATUS(st)==0;
}
}
struct ClipboardBridge::Impl{
 TextCallback cb; std::atomic<bool> running{false}; std::thread th; mutable std::mutex mu; std::string last;
 std::string read_host() const {
   std::string out;
   if(std::getenv("WAYLAND_DISPLAY")&&has_cmd("wl-paste")&&run_capture({"wl-paste","--no-newline"},out))return out;
   if(std::getenv("DISPLAY")&&has_cmd("xclip")&&run_capture({"xclip","-selection","clipboard","-o"},out))return out;
   if(std::getenv("DISPLAY")&&has_cmd("xsel")&&run_capture({"xsel","--clipboard","--output"},out))return out;
   std::lock_guard<std::mutex> lk(mu);return last;
 }
 bool write_host(const std::string& text){
   bool ok=false;
   if(std::getenv("WAYLAND_DISPLAY")&&has_cmd("wl-copy"))ok=run_stdin({"wl-copy"},text);
   else if(std::getenv("DISPLAY")&&has_cmd("xclip"))ok=run_stdin({"xclip","-selection","clipboard","-i"},text);
   else if(std::getenv("DISPLAY")&&has_cmd("xsel"))ok=run_stdin({"xsel","--clipboard","--input"},text);
   std::lock_guard<std::mutex> lk(mu);last=text;return ok;
 }
};
ClipboardBridge::ClipboardBridge():impl_(std::make_unique<Impl>()){}
ClipboardBridge::~ClipboardBridge(){stop();}
bool ClipboardBridge::start(TextCallback cb){
 impl_->cb=std::move(cb);impl_->last=impl_->read_host();impl_->running=true;
 impl_->th=std::thread([this]{while(impl_->running){std::this_thread::sleep_for(std::chrono::milliseconds(500));std::string cur=impl_->read_host();bool changed=false;{std::lock_guard<std::mutex> lk(impl_->mu);if(cur!=impl_->last){impl_->last=cur;changed=true;}}if(changed&&impl_->cb)impl_->cb(cur);}});
 return true;
}
void ClipboardBridge::stop(){impl_->running=false;if(impl_->th.joinable())impl_->th.join();}
bool ClipboardBridge::set_host_text(const std::string& t){return impl_->write_host(t);}
std::string ClipboardBridge::get_host_text() const {return impl_->read_host();}

struct WasapiAudioBridge::Impl{
 int fd=-1;pid_t pid=-1;std::string device;bool init=false;uint32_t rate=48000;uint16_t channels=2;
};
WasapiAudioBridge::WasapiAudioBridge():impl_(std::make_unique<Impl>()){}
WasapiAudioBridge::~WasapiAudioBridge(){shutdown();}
bool WasapiAudioBridge::initialize(uint32_t sample_rate,uint16_t channels){
 shutdown();impl_->rate=sample_rate;impl_->channels=channels;
 std::vector<std::string> argv;
 if(has_cmd("pw-cat")){argv={"pw-cat","--playback","--format=f32","--rate="+std::to_string(sample_rate),"--channels="+std::to_string(channels),"-"};impl_->device="PipeWire (pw-cat)";}
 else if(has_cmd("pacat")){argv={"pacat","--playback","--format=float32le","--rate="+std::to_string(sample_rate),"--channels="+std::to_string(channels),"--latency-msec=20"};impl_->device="PulseAudio/PipeWire-Pulse (pacat)";}
 else return false;
 int pipefd[2];if(::pipe(pipefd)!=0)return false;pid_t pid=::fork();if(pid<0){::close(pipefd[0]);::close(pipefd[1]);return false;}
 if(pid==0){::dup2(pipefd[0],STDIN_FILENO);::close(pipefd[0]);::close(pipefd[1]);std::vector<char*> a;for(auto&s:argv)a.push_back(s.data());a.push_back(nullptr);::execvp(a[0],a.data());::_exit(127);}
 ::close(pipefd[0]);impl_->fd=pipefd[1];impl_->pid=pid;impl_->init=true;return true;
}
void WasapiAudioBridge::shutdown(){
 if(impl_->fd>=0)::close(impl_->fd);impl_->fd=-1;
 if(impl_->pid>0){int st=0;for(int i=0;i<20;++i){if(::waitpid(impl_->pid,&st,WNOHANG)==impl_->pid){impl_->pid=-1;break;}std::this_thread::sleep_for(std::chrono::milliseconds(50));}if(impl_->pid>0){::kill(impl_->pid,SIGTERM);::waitpid(impl_->pid,&st,0);impl_->pid=-1;}}
 impl_->init=false;
}
bool WasapiAudioBridge::write_float_pcm(const float* samples,uint32_t frame_count){
 if(!impl_->init||impl_->fd<0||!samples)return false;
 const char* p=reinterpret_cast<const char*>(samples);size_t bytes=static_cast<size_t>(frame_count)*impl_->channels*sizeof(float),off=0;
 while(off<bytes){ssize_t n=::write(impl_->fd,p+off,bytes-off);if(n<=0)return false;off+=static_cast<size_t>(n);}return true;
}
std::string WasapiAudioBridge::device_name() const {return impl_->device;}
bool WasapiAudioBridge::is_initialized() const noexcept {return impl_->init;}

bool SharedFolderManager::add_mapping(const SharedFolderMapping& m,std::string& err){
 if(m.id.empty()||m.host_path.empty()){err="mapping id and host_path are required";return false;}
 std::error_code ec;if(!std::filesystem::is_directory(m.host_path,ec)){err="host_path is not a directory: "+m.host_path;return false;}
 for(auto&x:mappings_)if(x.id==m.id){x=m;return true;}
 mappings_.push_back(m);return true;
}
bool SharedFolderManager::remove_mapping(const std::string& id){
 for(size_t i=0;i<mappings_.size();++i)if(mappings_[i].id==id){mappings_.erase(mappings_.begin()+static_cast<long>(i));return true;}return false;
}
std::vector<SharedFolderMapping> SharedFolderManager::list() const {return mappings_;}
bool SharedFolderManager::resolve_safe_host_path(const std::string& id,const std::string& rel,std::string& out) const {
 for(auto&m:mappings_)if(m.id==id){
   namespace fs=std::filesystem;std::error_code ec;
   fs::path base=fs::weakly_canonical(fs::path(m.host_path),ec);if(ec)return false;
   fs::path target=fs::weakly_canonical(base/fs::path(rel),ec);if(ec)return false;
   std::string b=base.string(),t=target.string();
   if(t!=b&&(t.rfind(b+"/",0)!=0))return false;
   out=t;return true;
 }
 return false;
}
} // namespace wsm::services
