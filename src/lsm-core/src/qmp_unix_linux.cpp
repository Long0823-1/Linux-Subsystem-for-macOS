#include "lsm/qmp_unix.hpp"
#include "lsm/paths.hpp"
#include <algorithm>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <mutex>
#include <sstream>
#include <sys/socket.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>
namespace lsm::core {
namespace {
bool send_all(int fd,const std::string& s){size_t off=0;while(off<s.size()){ssize_t n=::send(fd,s.data()+off,s.size()-off,MSG_NOSIGNAL);if(n<=0)return false;off+=static_cast<size_t>(n);}return true;}
struct Conn{
 int fd=-1; std::string buf;
 ~Conn(){close();}
 void close(){if(fd>=0)::close(fd);fd=-1;buf.clear();}
 bool open_path(const std::string& path,uint32_t timeout_ms){
  fd=::socket(AF_UNIX,SOCK_STREAM|SOCK_CLOEXEC,0); if(fd<0)return false;
  timeval tv{static_cast<time_t>(timeout_ms/1000),static_cast<suseconds_t>((timeout_ms%1000)*1000)};
  setsockopt(fd,SOL_SOCKET,SO_RCVTIMEO,&tv,sizeof(tv)); setsockopt(fd,SOL_SOCKET,SO_SNDTIMEO,&tv,sizeof(tv));
  sockaddr_un a{};a.sun_family=AF_UNIX;if(path.size()>=sizeof(a.sun_path)){close();return false;}
  std::memcpy(a.sun_path,path.c_str(),path.size()+1);
  if(::connect(fd,reinterpret_cast<sockaddr*>(&a),sizeof(a))!=0){close();return false;}
  std::string line; if(!read_line(line)||!command("{\"execute\":\"qmp_capabilities\"}",line)){close();return false;} return true;
 }
 bool read_line(std::string& line){
  for(;;){auto nl=buf.find('\n');if(nl!=std::string::npos){line=buf.substr(0,nl);if(!line.empty()&&line.back()=='\r')line.pop_back();buf.erase(0,nl+1);return true;}
   char tmp[8192];ssize_t n=::recv(fd,tmp,sizeof(tmp),0);if(n<=0)return false;buf.append(tmp,static_cast<size_t>(n));if(buf.size()>(1u<<20))return false;}
 }
 bool command(const std::string& cmd,std::string& resp){
  if(fd<0||!send_all(fd,cmd+"\n"))return false; std::string line;
  for(int i=0;i<64;++i){if(!read_line(line))return false;
   if(line.find("\"return\"")!=std::string::npos||line.find("\"error\"")!=std::string::npos){resp=line;return line.find("\"return\"")!=std::string::npos;}}
  return false;
 }
};
std::string json_escape_path(std::string s){std::string o;for(char c:s){if(c=='"'||c=='\\')o+='\\';o+=c;}return o;}
int64_t now_ms(){return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();}
}
bool ascii_to_qmp_key(char c,QmpKeySpec& out){
 static constexpr const char* letters[26]={"a","b","c","d","e","f","g","h","i","j","k","l","m","n","o","p","q","r","s","t","u","v","w","x","y","z"};
 static constexpr const char* digits[10]={"0","1","2","3","4","5","6","7","8","9"};
 if(c>='a'&&c<='z'){out={false,letters[c-'a']};return true;}
 if(c>='A'&&c<='Z'){out={true,letters[c-'A']};return true;}
 if(c>='0'&&c<='9'){out={false,digits[c-'0']};return true;}
 switch(c){
  case ' ':out={false,"spc"};return true;case '-':out={false,"minus"};return true;case '_':out={true,"minus"};return true;
  case '=':out={false,"equal"};return true;case '+':out={true,"equal"};return true;case '/':out={false,"slash"};return true;
  case '?':out={true,"slash"};return true;case '\\':out={false,"backslash"};return true;case '|':out={true,"backslash"};return true;
  case '.':out={false,"dot"};return true;case '>':out={true,"dot"};return true;case ',':out={false,"comma"};return true;
  case '<':out={true,"comma"};return true;case ';':out={false,"semicolon"};return true;case ':':out={true,"semicolon"};return true;
  case '\'':out={false,"apostrophe"};return true;case '"':out={true,"apostrophe"};return true;case '\n':out={false,"ret"};return true;
  case '\t':out={false,"tab"};return true;case '!':out={true,"1"};return true;case '@':out={true,"2"};return true;
  case '#':out={true,"3"};return true;case '$':out={true,"4"};return true;case '%':out={true,"5"};return true;
  case '^':out={true,"6"};return true;case '&':out={true,"7"};return true;case '*':out={true,"8"};return true;
  case '(':out={true,"9"};return true;case ')':out={true,"0"};return true;case '[':out={false,"bracket_left"};return true;
  case '{':out={true,"bracket_left"};return true;case ']':out={false,"bracket_right"};return true;case '}':out={true,"bracket_right"};return true;
  case '`':out={false,"grave_accent"};return true;case '~':out={true,"grave_accent"};return true;default:return false;
 }
}
std::string build_input_key_event_cmd(const std::vector<std::pair<std::string,bool>>& events){
 std::string cmd="{\"execute\":\"input-send-event\",\"arguments\":{\"events\":[";
 for(size_t i=0;i<events.size();++i){if(i)cmd+=',';cmd+="{\"type\":\"key\",\"data\":{\"down\":";cmd+=events[i].second?"true":"false";cmd+=",\"key\":{\"type\":\"qcode\",\"data\":\""+events[i].first+"\"}}}";}
 return cmd+"]}}";
}
QmpUnixClient::QmpUnixClient(std::string socket_path):socket_path_(std::move(socket_path)){
 if(socket_path_.empty()){const char* e=(std::getenv("LSM_QMP_SOCKET")?std::getenv("LSM_QMP_SOCKET"):std::getenv("WSM_QMP_SOCKET"));socket_path_=e&&*e?e:resolve_vm_dir(resolve_lsm_root())+"/qmp.sock";}
 // reims-ctl puts QMP in $XDG_RUNTIME_DIR/reims-ctl/<vm>.qmp, not in the
 // VM folder. A missing vm_dir/qmp.sock used to make vm_running() always
 // false (installer capture dead, TCC csr restore attempted while running).
 const std::string suffix="/qmp.sock";
 if(socket_path_.size()>suffix.size()&&
    socket_path_.compare(socket_path_.size()-suffix.size(),suffix.size(),suffix)==0&&
    ::access(socket_path_.c_str(),F_OK)!=0){
  std::string dir=socket_path_.substr(0,socket_path_.size()-suffix.size());
  std::string vm=dir.substr(dir.find_last_of('/')+1);
  std::vector<std::string> bases;
  if(const char* x=std::getenv("XDG_RUNTIME_DIR");x&&*x)bases.push_back(x);
  bases.push_back("/run/user/"+std::to_string(::getuid()));
  for(auto&b:bases){
   std::string cand=b+"/reims-ctl/"+vm+".qmp";
   if(::access(cand.c_str(),F_OK)==0){socket_path_=cand;break;}
  }
 }
}
bool QmpUnixClient::execute(const std::string& cmd,std::string& resp,uint32_t timeout_ms)const{Conn c;return c.open_path(socket_path_,timeout_ms)&&c.command(cmd,resp);}
bool QmpUnixClient::capture_screendump_ppm(const std::string& out,std::string& err)const{
 std::string resp;std::string cmd="{\"execute\":\"screendump\",\"arguments\":{\"filename\":\""+json_escape_path(out)+"\",\"device\":\"gfx\",\"head\":0,\"format\":\"ppm\"}}";
 if(!execute(cmd,resp,5000)){err=resp.empty()?"QMP AF_UNIX screendump failed":resp;return false;}return true;
}
bool QmpUnixClient::send_mouse_click(int32_t x,int32_t y,const std::string& button)const{
 Conn c;if(!c.open_path(socket_path_,2000))return false;std::string resp;
 auto move=[&](int32_t mx,int32_t my){std::ostringstream o;o<<"{\"execute\":\"input-send-event\",\"arguments\":{\"device\":\"gfx\",\"head\":0,\"events\":[{\"type\":\"abs\",\"data\":{\"axis\":\"x\",\"value\":"<<mx<<"}},{\"type\":\"abs\",\"data\":{\"axis\":\"y\",\"value\":"<<my<<"}}]}}";return c.command(o.str(),resp);};
 move(x>=64?x-64:x+64,y);std::this_thread::sleep_for(std::chrono::milliseconds(30));
 if(!move(x,y))return false;std::this_thread::sleep_for(std::chrono::milliseconds(80));
 std::string down="{\"execute\":\"input-send-event\",\"arguments\":{\"events\":[{\"type\":\"btn\",\"data\":{\"down\":true,\"button\":\""+button+"\"}}]}}";
 std::string up="{\"execute\":\"input-send-event\",\"arguments\":{\"events\":[{\"type\":\"btn\",\"data\":{\"down\":false,\"button\":\""+button+"\"}}]}}";
 if(!c.command(down,resp))return false;std::this_thread::sleep_for(std::chrono::milliseconds(80));
 if(c.command(up,resp))return true;c.command(up,resp);return false;
}
bool QmpUnixClient::send_key_qcode(const std::string& q)const{
 // Use QMP send-key, not input-send-event: measured on Tahoe
 // 2026-12-07, input-send-event key events (even held 250 ms) never
 // moved the OpenCore picker selection or confirmed the Recovery
 // Language picker, while send-key with hold-time did both. The
 // input-send-event path apparently reaches a keyboard OpenCore's
 // USB stack does not poll.
 std::string resp;
 // QEMU serves one client per QMP socket; a screendump or status
 // poll that just closed can still be occupying it, which made
 // every picker Right fail while a manual send-key succeeded
 // (Tahoe 2026-12-07). Retry briefly instead of giving up.
 for(int i=0;i<8;++i){
   if(execute("{\"execute\":\"send-key\",\"arguments\":{\"keys\":[{\"type\":\"qcode\",\"data\":\""+q+"\"}],\"hold-time\":200}}",resp,5000))
     return true;
   std::this_thread::sleep_for(std::chrono::milliseconds(400));
 }
 return false;
}
bool QmpUnixClient::send_key_combo(const std::vector<std::string>& qs,uint32_t hold_ms)const{
 if(qs.empty())return true;Conn c;if(!c.open_path(socket_path_,2000))return false;std::string resp;
 std::vector<std::pair<std::string,bool>> down,up;for(auto&q:qs)down.emplace_back(q,true);for(auto it=qs.rbegin();it!=qs.rend();++it)up.emplace_back(*it,false);
 if(!c.command(build_input_key_event_cmd(down),resp)){c.command(build_input_key_event_cmd(up),resp);return false;}
 if(hold_ms)std::this_thread::sleep_for(std::chrono::milliseconds(hold_ms));
 if(c.command(build_input_key_event_cmd(up),resp))return true;c.command(build_input_key_event_cmd(up),resp);return false;
}
bool QmpUnixClient::type_ascii_text(const std::string& text,uint32_t hold_ms,uint32_t gap_ms)const{
 if(text.empty())return true;Conn c;if(!c.open_path(socket_path_,2000))return false;std::string resp;
 auto send_one=[&](const std::string&q,bool d){return c.command(build_input_key_event_cmd({{q,d}}),resp);};
 if(!c.command(build_input_key_event_cmd({{"shift",false},{"shift_r",false},{"ctrl",false},{"ctrl_r",false},{"meta_l",false},{"meta_r",false}}),resp))return false;
 bool shift=false;
 for(char ch:text){QmpKeySpec s{};if(!ascii_to_qmp_key(ch,s)){if(shift)send_one("shift",false);return false;}
  if(s.shift!=shift){if(!send_one("shift",s.shift)){send_one("shift",false);return false;}shift=s.shift;if(hold_ms)std::this_thread::sleep_for(std::chrono::milliseconds(hold_ms));}
  if(!send_one(s.qcode,true)){send_one(s.qcode,false);if(shift)send_one("shift",false);return false;}
  if(hold_ms)std::this_thread::sleep_for(std::chrono::milliseconds(hold_ms));
  if(!send_one(s.qcode,false)){send_one(s.qcode,false);if(shift)send_one("shift",false);return false;}
  if(gap_ms)std::this_thread::sleep_for(std::chrono::milliseconds(gap_ms));}
 if(shift&&!send_one("shift",false)){send_one("shift",false);return false;}return true;
}
bool ppm_file_to_bmp_bytes(const std::string& path,std::vector<uint8_t>& out){
 std::ifstream f(path,std::ios::binary);if(!f)return false;std::string magic;int w=0,h=0,maxv=0;f>>magic>>w>>h>>maxv;
 if(magic!="P6"||w<=0||h<=0||w>4096||h>4096||maxv!=255)return false;f.get();
 std::vector<uint8_t> rgb(static_cast<size_t>(w)*h*3);f.read(reinterpret_cast<char*>(rgb.data()),rgb.size());if(!f)return false;
 int ow=w>1280?w/2:w,oh=w>1280?h/2:h,step=w>1280?2:1;uint32_t stride=(ow*3+3)&~3u,img=stride*oh,total=54+img;
 out.assign(total,0);out[0]='B';out[1]='M';std::memcpy(&out[2],&total,4);uint32_t off=54,hs=40;std::memcpy(&out[10],&off,4);std::memcpy(&out[14],&hs,4);
 int32_t bw=ow,bh=-oh;std::memcpy(&out[18],&bw,4);std::memcpy(&out[22],&bh,4);uint16_t planes=1,bpp=24;std::memcpy(&out[26],&planes,2);std::memcpy(&out[28],&bpp,2);std::memcpy(&out[34],&img,4);
 for(int y=0;y<oh;++y){uint8_t* dst=&out[54+static_cast<size_t>(y)*stride];const uint8_t* src=&rgb[static_cast<size_t>(y*step)*w*3];
  for(int x=0;x<ow;++x){const uint8_t* px=src+static_cast<size_t>(x*step)*3;dst[x*3]=px[2];dst[x*3+1]=px[1];dst[x*3+2]=px[0];}}
 return true;
}
QmpSession::QmpSession(std::string own,std::string fallback):own_(std::move(own)),fallback_(std::move(fallback)),mu_(new std::mutex){}
QmpSession::~QmpSession(){close();delete static_cast<std::mutex*>(mu_);}
void QmpSession::close(){std::lock_guard<std::mutex> lk(*static_cast<std::mutex*>(mu_));if(sock_!=~static_cast<uintptr_t>(0))::close(static_cast<int>(sock_));sock_=~static_cast<uintptr_t>(0);buf_.clear();}
bool QmpSession::read_line_locked(std::string& line){
 for(;;){auto nl=buf_.find('\n');if(nl!=std::string::npos){line=buf_.substr(0,nl);if(!line.empty()&&line.back()=='\r')line.pop_back();buf_.erase(0,nl+1);return true;}
  char tmp[8192];ssize_t n=::recv(static_cast<int>(sock_),tmp,sizeof(tmp),0);if(n<=0)return false;buf_.append(tmp,static_cast<size_t>(n));if(buf_.size()>(1u<<20))return false;}
}
bool QmpSession::connect_locked(uint32_t timeout_ms){
 if(sock_!=~static_cast<uintptr_t>(0))return true;if(own_.empty()||now_ms()<retry_after_ms_)return false;
 int fd=::socket(AF_UNIX,SOCK_STREAM|SOCK_CLOEXEC,0);if(fd<0)return false;
 timeval tv{static_cast<time_t>(timeout_ms/1000),static_cast<suseconds_t>((timeout_ms%1000)*1000)};
 setsockopt(fd,SOL_SOCKET,SO_RCVTIMEO,&tv,sizeof(tv));setsockopt(fd,SOL_SOCKET,SO_SNDTIMEO,&tv,sizeof(tv));
 sockaddr_un a{};a.sun_family=AF_UNIX;if(own_.size()>=sizeof(a.sun_path)){::close(fd);return false;}std::memcpy(a.sun_path,own_.c_str(),own_.size()+1);
 if(::connect(fd,reinterpret_cast<sockaddr*>(&a),sizeof(a))!=0){::close(fd);retry_after_ms_=now_ms()+2000;return false;}
 sock_=static_cast<uintptr_t>(fd);buf_.clear();std::string line;
 if(!read_line_locked(line)||!send_all(fd,"{\"execute\":\"qmp_capabilities\"}\n")){::close(fd);sock_=~static_cast<uintptr_t>(0);return false;}
 while(read_line_locked(line)){if(line.find("\"return\"")!=std::string::npos)return true;if(line.find("\"error\"")!=std::string::npos)break;}
 ::close(fd);sock_=~static_cast<uintptr_t>(0);return false;
}
bool QmpSession::execute(const std::string& cmd,std::string& resp,uint32_t timeout_ms){
 {std::lock_guard<std::mutex> lk(*static_cast<std::mutex*>(mu_));
  for(int attempt=0;attempt<2;++attempt){if(!connect_locked(timeout_ms))break;
   timeval tv{static_cast<time_t>(timeout_ms/1000),static_cast<suseconds_t>((timeout_ms%1000)*1000)};
   setsockopt(static_cast<int>(sock_),SOL_SOCKET,SO_RCVTIMEO,&tv,sizeof(tv));
   bool sent=send_all(static_cast<int>(sock_),cmd+"\n");std::string line;
   while(sent&&read_line_locked(line)){if(line.find("\"return\"")!=std::string::npos||line.find("\"error\"")!=std::string::npos){resp=line;return line.find("\"return\"")!=std::string::npos;}}
   ::close(static_cast<int>(sock_));sock_=~static_cast<uintptr_t>(0);buf_.clear();}}
 return QmpUnixClient(fallback_).execute(cmd,resp,timeout_ms);
}
bool QmpSession::capture_screendump_ppm(const std::string& out,std::string& err){
 std::string resp;if(!execute("{\"execute\":\"screendump\",\"arguments\":{\"filename\":\""+json_escape_path(out)+"\",\"device\":\"gfx\",\"head\":0,\"format\":\"ppm\"}}",resp,5000)){err=resp.empty()?"QMP screendump failed":resp;return false;}return true;
}
} // namespace lsm::core
