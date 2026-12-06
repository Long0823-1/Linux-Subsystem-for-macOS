#include "wsm/updater.hpp"
#include "wsm/version.hpp"
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>
namespace wsm::runtime {
namespace {
std::vector<long> parts(const std::string& s){std::vector<long> v;std::string cur;for(char c:s){if(std::isdigit((unsigned char)c))cur+=c;else if(c=='.'){v.push_back(cur.empty()?0:std::stol(cur));cur.clear();}}v.push_back(cur.empty()?0:std::stol(cur));return v;}
std::string esc(const std::string& s){std::string o;for(char c:s){if(c=='"'||c=='\\')o+='\\';if(c=='\n')o+="\\n";else o+=c;}return o;}
bool capture(const std::vector<std::string>& argv,std::string& out){
 int p[2];if(::pipe(p)!=0)return false;pid_t pid=::fork();if(pid<0){::close(p[0]);::close(p[1]);return false;}
 if(pid==0){::dup2(p[1],STDOUT_FILENO);::close(p[0]);::close(p[1]);std::vector<char*> a;for(auto&s:argv)a.push_back(const_cast<char*>(s.c_str()));a.push_back(nullptr);::execvp(a[0],a.data());::_exit(127);}
 ::close(p[1]);char buf[4096];ssize_t n;out.clear();while((n=::read(p[0],buf,sizeof(buf)))>0)out.append(buf,static_cast<size_t>(n));::close(p[0]);
 int st=0;::waitpid(pid,&st,0);return WIFEXITED(st)&&WEXITSTATUS(st)==0;
}
std::string json_string(const std::string& s,const std::string& key){
 std::string needle="\""+key+"\"";auto p=s.find(needle);if(p==std::string::npos)return {};p=s.find(':',p+needle.size());if(p==std::string::npos)return {};
 p=s.find('"',p);if(p==std::string::npos)return {};std::string o;for(size_t i=p+1;i<s.size();++i){if(s[i]=='\\'&&i+1<s.size())o+=s[++i];else if(s[i]=='"')break;else o+=s[i];}return o;
}
}
int compare_versions(const std::string& a,const std::string& b){
 auto x=parts(a),y=parts(b);size_t n=std::max(x.size(),y.size());
 for(size_t i=0;i<n;++i){long xv=i<x.size()?x[i]:0,yv=i<y.size()?y[i]:0;if(xv<yv)return -1;if(xv>yv)return 1;}return 0;
}
Updater::Updater(std::string root):root_(std::move(root)){
 st_.current=kWsmVersion;
 std::ifstream f(std::filesystem::path(root_)/"runtime"/"config"/"update-auto.txt");std::string v;if(std::getline(f,v))st_.automatic=(v=="on"||v=="true"||v=="1");
}
Updater::~Updater(){if(worker_.joinable())worker_.join();}
UpdateState Updater::state() const {std::lock_guard<std::mutex> lk(mu_);return st_;}
std::string Updater::state_json() const {
 auto s=state();std::ostringstream o;
 o<<"{\"current\":\""<<esc(s.current)<<"\",\"latest\":\""<<esc(s.latest)<<"\",\"available\":"<<(s.available?"true":"false")
  <<",\"checking\":"<<(s.checking?"true":"false")<<",\"installing\":false,\"automatic\":"<<(s.automatic?"true":"false")
  <<",\"winget\":false,\"platform\":\"linux\",\"error\":\""<<esc(s.error)<<"\",\"checked_at\":"<<s.checked_at<<"}";
 return o.str();
}
void Updater::set_automatic(bool on){
 {std::lock_guard<std::mutex> lk(mu_);st_.automatic=on;}
 std::error_code ec;auto dir=std::filesystem::path(root_)/"runtime"/"config";std::filesystem::create_directories(dir,ec);
 std::ofstream f(dir/"update-auto.txt",std::ios::trunc);f<<(on?"on\n":"off\n");
}
void Updater::check_async(){
 if(busy_.exchange(true))return;
 if(worker_.joinable())worker_.join();
 worker_=std::thread([this]{check_now();busy_=false;});
}
void Updater::check_now(){
 {std::lock_guard<std::mutex> lk(mu_);st_.checking=true;st_.error.clear();}
 std::string body;
 bool ok=capture({"curl","-fsSL","--max-time","20","-H","Accept: application/vnd.github+json","https://api.github.com/repos/Long0823-1/WSM-Linux/releases/latest"},body);
 std::lock_guard<std::mutex> lk(mu_);st_.checking=false;st_.checked_at=std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
 if(!ok){st_.error="update check failed (curl/GitHub unreachable)";return;}
 std::string tag=json_string(body,"tag_name");if(!tag.empty()&&tag[0]=='v')tag.erase(tag.begin());
 st_.latest=tag;st_.available=!tag.empty()&&compare_versions(tag,st_.current)>0;
}
bool Updater::detect_winget() const {return false;}
bool Updater::install(std::string& error){
 error="Automatic self-update is not available on Arch Linux; update the local checkout/package and reinstall WSM. Runtime data is preserved.";
 return false;
}
void Updater::tick(bool){
 auto s=state();auto now=std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
 if(s.checked_at==0||now-s.checked_at>86400)check_async();
}
} // namespace wsm::runtime
