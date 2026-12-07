#include "lsm/qmp_unix.hpp"
#include "lsm/paths.hpp"
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <sys/socket.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>
namespace lsm::core {
namespace {
// Sends all of s; sent reports how many bytes were handed to the socket
// even on failure, so callers can tell "never transmitted" (safe to
// reconnect and send) from "possibly executed" (must not resend).
bool send_all(int fd,const std::string& s,size_t& sent){
 sent=0;
 while(sent<s.size()){
  ssize_t n=::send(fd,s.data()+sent,s.size()-sent,MSG_NOSIGNAL);
  if(n<0&&errno==EINTR)continue;
  if(n<=0)return false;
  sent+=static_cast<size_t>(n);
 }
 return true;
}
bool send_all(int fd,const std::string& s){size_t sent=0;return send_all(fd,s,sent);}
void set_timeouts(int fd,uint32_t timeout_ms){
 timeval tv{static_cast<time_t>(timeout_ms/1000),static_cast<suseconds_t>((timeout_ms%1000)*1000)};
 setsockopt(fd,SOL_SOCKET,SO_RCVTIMEO,&tv,sizeof(tv));
 setsockopt(fd,SOL_SOCKET,SO_SNDTIMEO,&tv,sizeof(tv));
}
// A reused connection whose peer (QEMU) has exited reads as EOF on peek;
// pending async events or EAGAIN mean it is still usable. Checking before
// sending lets a QEMU restart be recovered by reconnecting instead of
// discovering the dead connection only after the command was written.
bool fd_alive(int fd){
 if(fd<0)return false;
 char c;ssize_t n=::recv(fd,&c,1,MSG_PEEK|MSG_DONTWAIT);
 if(n>0)return true;
 if(n==0)return false;
 return errno==EAGAIN||errno==EWOULDBLOCK||errno==EINTR;
}

// QEMU serves exactly one client per QMP socket. Opening a fresh
// connection per command made screendump/status polls and send-key race
// for that single slot through the listen backlog: the picker Right
// send-key failed every time while screendumps kept reconnecting
// (Tahoe 2026-12-07). So all QmpUnixClient instances for the same socket
// path in this process share one persistent connection, serialized by
// its mutex (the class header carries no per-instance state, hence the
// path-keyed registry). The connection is kept open between commands
// and re-established when QEMU restarts. It is closed after a few
// idle seconds so another process (e.g. a manual CLI QMP command) is
// not locked out of the single slot forever by a daemon that merely
// polled status once; the next command here reconnects, still under
// the mutex, so this process never races itself.
int64_t now_ms(){return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();}
struct SharedConn{
 std::mutex mu;
 std::atomic<int> fd{-1};
 std::atomic<int64_t> last_used_ms{0};
 std::string buf;
 ~SharedConn(){close_locked();}
 void close_locked(){int old=fd.exchange(-1);if(old>=0)::close(old);buf.clear();}
 bool read_line_locked(std::string& line){
  for(;;){
   auto nl=buf.find('\n');
   if(nl!=std::string::npos){line=buf.substr(0,nl);if(!line.empty()&&line.back()=='\r')line.pop_back();buf.erase(0,nl+1);return true;}
   char tmp[8192];ssize_t n=::recv(fd,tmp,sizeof(tmp),0);
   if(n<0&&errno==EINTR)continue;
   if(n<=0)return false;
   buf.append(tmp,static_cast<size_t>(n));
   if(buf.size()>(1u<<20))return false;
  }
 }
 // One command/response round trip on an established connection.
 // Returns true on a "return" response, false on an "error" response
 // (connection kept: the protocol is still in sync) or on transport
 // failure (connection closed: its state is unknown). may_have_sent is
 // set once any byte of the command was transmitted; after that the
 // command may already have executed, so callers must not resend it
 // (a duplicated picker Right would select Reset NVRAM).
 bool command_locked(const std::string& cmd,std::string& resp,uint32_t timeout_ms,bool& may_have_sent){
  may_have_sent=false;
  if(fd<0)return false;
  last_used_ms=now_ms();
  set_timeouts(fd,timeout_ms); // timeout is per command, not per connection
  size_t sent=0;
  if(!send_all(fd,cmd+"\n",sent)){may_have_sent=sent>0;close_locked();return false;}
  may_have_sent=true;
  std::string line;
  for(int i=0;i<64;++i){
   if(!read_line_locked(line)){close_locked();return false;}
   if(line.find("\"return\"")!=std::string::npos){resp=line;return true;}
   if(line.find("\"error\"")!=std::string::npos){resp=line;return false;}
   // Async event: keep waiting for this command's response.
  }
  close_locked();return false; // desynchronized
 }
 // Connect + greeting + qmp_capabilities. No user command is sent in
 // this phase, so a failure here is safe to retry on a new connection.
 bool connect_locked(const std::string& path,uint32_t timeout_ms){
  close_locked();
  fd=::socket(AF_UNIX,SOCK_STREAM|SOCK_CLOEXEC,0);if(fd<0)return false;
  set_timeouts(fd,timeout_ms);
  sockaddr_un a{};a.sun_family=AF_UNIX;
  if(path.size()>=sizeof(a.sun_path)){close_locked();return false;}
  std::memcpy(a.sun_path,path.c_str(),path.size()+1);
  if(::connect(fd,reinterpret_cast<sockaddr*>(&a),sizeof(a))!=0){close_locked();return false;}
  std::string line;bool sent=false;
  if(!read_line_locked(line)||
     !command_locked("{\"execute\":\"qmp_capabilities\"}",line,timeout_ms,sent)){
   close_locked();return false;
  }
  return true;
 }
};

std::shared_ptr<SharedConn> shared_conn_for(const std::string& path){
 static std::mutex reg_mu;
 static std::map<std::string,std::shared_ptr<SharedConn>> reg;
 std::lock_guard<std::mutex> lk(reg_mu);
 auto it=reg.find(path);
 if(it!=reg.end())return it->second;
 if(reg.size()>=32){
  // Bound the registry (distinct paths are few in practice): evict
  // idle connections nobody else references. use_count==1 means only
  // the registry holds it, so no caller can be about to use the
  // evicted entry and open a second connection for the same path.
  for(auto itr=reg.begin();itr!=reg.end()&&reg.size()>=32;){
   std::unique_lock<std::mutex> clk(itr->second->mu,std::try_to_lock);
   if(clk.owns_lock()&&itr->second.use_count()==1){
    itr->second->close_locked();itr=reg.erase(itr);
   }else ++itr;
  }
 }
 auto conn=std::make_shared<SharedConn>();
 reg[path]=conn;
 // Idle expiry (see SharedConn comment). Weak reference: the thread
 // ends once the registry evicts the entry and callers drop it.
 std::weak_ptr<SharedConn> weak=conn;
 std::thread([weak]{
  for(;;){
   std::this_thread::sleep_for(std::chrono::milliseconds(500));
   auto c=weak.lock();if(!c)return;
   if(c->fd<0||now_ms()-c->last_used_ms.load()<=3000)continue;
   std::unique_lock<std::mutex> clk(c->mu,std::try_to_lock);
   if(clk.owns_lock()&&c->fd>=0&&now_ms()-c->last_used_ms.load()>3000)
    c->close_locked();
  }
 }).detach();
 return conn;
}

// Runs one command on conn (mutex already held), reconnecting when the
// persistent connection is dead. Retries happen only before the
// command is transmitted: connect/greeting/capabilities failures and
// zero-byte sends on a stale connection. Once any byte was sent, a
// lost response is reported as failure without resending.
bool command_with_reconnect_locked(SharedConn& conn,const std::string& path,
                                   const std::string& cmd,std::string& resp,
                                   uint32_t timeout_ms,bool& may_have_sent){
 may_have_sent=false;
 const auto start=std::chrono::steady_clock::now();
 for(int attempt=0;attempt<3;++attempt){
  if(conn.fd>=0&&!fd_alive(conn.fd))conn.close_locked();
  if(conn.fd<0&&!conn.connect_locked(path,timeout_ms)){
   // Retry fast pre-command failures (QEMU restarting, socket not
   // listening yet). If the greeting already burned the whole
   // timeout, another process holds the single QMP slot; leave
   // further retrying to the caller instead of stalling polls.
   auto elapsed=std::chrono::duration_cast<std::chrono::milliseconds>(
       std::chrono::steady_clock::now()-start).count();
   if(attempt<2&&elapsed<static_cast<int64_t>(timeout_ms)){
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    continue;
   }
   return false;
  }
  if(conn.command_locked(cmd,resp,timeout_ms,may_have_sent))return true;
  if(may_have_sent)return false; // possibly executed: never resend
  // Zero bytes transmitted on a dead reused connection: loop around,
  // reconnect, and send for the first time.
 }
 return false;
}

bool execute_shared(const std::string& path,const std::string& cmd,std::string& resp,
                    uint32_t timeout_ms,bool& may_have_sent){
 auto conn=shared_conn_for(path);
 std::lock_guard<std::mutex> lk(conn->mu);
 return command_with_reconnect_locked(*conn,path,cmd,resp,timeout_ms,may_have_sent);
}

// Holds the shared connection's mutex across a multi-command sequence
// (mouse click, key combo, typing) so another thread's command cannot
// interleave between key-down and key-up.
struct LockedSharedConn{
 std::shared_ptr<SharedConn> conn;
 std::unique_lock<std::mutex> lk;
 std::string path;
 explicit LockedSharedConn(std::string p)
     :conn(shared_conn_for(p)),lk(conn->mu),path(std::move(p)){}
 bool command(const std::string& cmd,std::string& resp,uint32_t timeout_ms=2000){
  bool may_have_sent=false;
  return command_with_reconnect_locked(*conn,path,cmd,resp,timeout_ms,may_have_sent);
 }
};

std::string json_escape_path(std::string s){std::string o;for(char c:s){if(c=='"'||c=='\\')o+='\\';o+=c;}return o;}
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
bool QmpUnixClient::execute(const std::string& cmd,std::string& resp,uint32_t timeout_ms)const{
 bool may_have_sent=false;
 return execute_shared(socket_path_,cmd,resp,timeout_ms,may_have_sent);
}
bool QmpUnixClient::capture_screendump_ppm(const std::string& out,std::string& err)const{
 std::string resp;std::string cmd="{\"execute\":\"screendump\",\"arguments\":{\"filename\":\""+json_escape_path(out)+"\",\"device\":\"gfx\",\"head\":0,\"format\":\"ppm\"}}";
 if(!execute(cmd,resp,5000)){err=resp.empty()?"QMP AF_UNIX screendump failed":resp;return false;}return true;
}
bool QmpUnixClient::send_mouse_click(int32_t x,int32_t y,const std::string& button)const{
 LockedSharedConn c(socket_path_);std::string resp;
 auto move=[&](int32_t mx,int32_t my){std::ostringstream o;o<<"{\"execute\":\"input-send-event\",\"arguments\":{\"device\":\"gfx\",\"head\":0,\"events\":[{\"type\":\"abs\",\"data\":{\"axis\":\"x\",\"value\":"<<mx<<"}},{\"type\":\"abs\",\"data\":{\"axis\":\"y\",\"value\":"<<my<<"}}]}}";return c.command(o.str(),resp);};
 move(x>=64?x-64:x+64,y);std::this_thread::sleep_for(std::chrono::milliseconds(30));
 if(!move(x,y))return false;std::this_thread::sleep_for(std::chrono::milliseconds(80));
 std::string down="{\"execute\":\"input-send-event\",\"arguments\":{\"events\":[{\"type\":\"btn\",\"data\":{\"down\":true,\"button\":\""+button+"\"}}]}}";
 std::string up="{\"execute\":\"input-send-event\",\"arguments\":{\"events\":[{\"type\":\"btn\",\"data\":{\"down\":false,\"button\":\""+button+"\"}}]}}";
 if(!c.command(down,resp))return false;std::this_thread::sleep_for(std::chrono::milliseconds(80));
 if(c.command(up,resp))return true;c.command(up,resp);return false;
}
bool QmpUnixClient::send_key_qcode(const std::string& q)const{
 std::string resp;return send_key_qcode(q,resp);
}
bool QmpUnixClient::send_key_qcode(const std::string& q,std::string& resp)const{
 // Use QMP send-key, not input-send-event: measured on Tahoe
 // 2026-12-07, input-send-event key events (even held 250 ms) never
 // moved the OpenCore picker selection or confirmed the Recovery
 // Language picker, while send-key with hold-time did both. The
 // input-send-event path apparently reaches a keyboard OpenCore's
 // USB stack does not poll.
 // Screendump and send-key now share one persistent connection, so
 // they no longer race for QEMU's single QMP slot. Retry only
 // failures before the command was transmitted (another process
 // holding the slot, QEMU restarting): resending after a lost
 // response could deliver Right twice and select Reset NVRAM.
 // resp keeps the last QMP reply (error JSON included); a transport
 // failure with no reply is reported as such, never left empty, so
 // the caller can log the actual failure mode (Tahoe 2026-12-08:
 // picker send-key FAILED every time with nothing in the log while
 // the identical manual QMP JSON succeeded).
 resp.clear();
 for(int i=0;i<8;++i){
   bool may_have_sent=false;
   std::string attempt_resp;
   if(execute_shared(socket_path_,
        "{\"execute\":\"send-key\",\"arguments\":{\"keys\":[{\"type\":\"qcode\",\"data\":\""+q+"\"}],\"hold-time\":200}}",
        attempt_resp,5000,may_have_sent)){
     resp=attempt_resp;
     return true;
   }
   resp=attempt_resp.empty()
     ?(may_have_sent?"(no QMP response; command may have been transmitted)"
                    :"(no QMP response; command was not transmitted)")
     :attempt_resp;
   if(may_have_sent)return false;
   std::this_thread::sleep_for(std::chrono::milliseconds(400));
 }
 return false;
}
bool QmpUnixClient::send_key_combo(const std::vector<std::string>& qs,uint32_t hold_ms)const{
 if(qs.empty())return true;LockedSharedConn c(socket_path_);std::string resp;
 std::vector<std::pair<std::string,bool>> down,up;for(auto&q:qs)down.emplace_back(q,true);for(auto it=qs.rbegin();it!=qs.rend();++it)up.emplace_back(*it,false);
 if(!c.command(build_input_key_event_cmd(down),resp)){c.command(build_input_key_event_cmd(up),resp);return false;}
 if(hold_ms)std::this_thread::sleep_for(std::chrono::milliseconds(hold_ms));
 if(c.command(build_input_key_event_cmd(up),resp))return true;c.command(build_input_key_event_cmd(up),resp);return false;
}
bool QmpUnixClient::type_ascii_text(const std::string& text,uint32_t hold_ms,uint32_t gap_ms)const{
 if(text.empty())return true;LockedSharedConn c(socket_path_);std::string resp;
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
  char tmp[8192];ssize_t n=::recv(static_cast<int>(sock_),tmp,sizeof(tmp),0);if(n<0&&errno==EINTR)continue;if(n<=0)return false;buf_.append(tmp,static_cast<size_t>(n));if(buf_.size()>(1u<<20))return false;}
}
bool QmpSession::connect_locked(uint32_t timeout_ms){
 if(sock_!=~static_cast<uintptr_t>(0)){
  if(fd_alive(static_cast<int>(sock_)))return true;
  ::close(static_cast<int>(sock_));sock_=~static_cast<uintptr_t>(0);buf_.clear();
 }
 if(own_.empty()||now_ms()<retry_after_ms_)return false;
 int fd=::socket(AF_UNIX,SOCK_STREAM|SOCK_CLOEXEC,0);if(fd<0)return false;
 set_timeouts(fd,timeout_ms);
 sockaddr_un a{};a.sun_family=AF_UNIX;if(own_.size()>=sizeof(a.sun_path)){::close(fd);return false;}std::memcpy(a.sun_path,own_.c_str(),own_.size()+1);
 if(::connect(fd,reinterpret_cast<sockaddr*>(&a),sizeof(a))!=0){::close(fd);retry_after_ms_=now_ms()+2000;return false;}
 sock_=static_cast<uintptr_t>(fd);buf_.clear();std::string line;
 if(!read_line_locked(line)||!send_all(fd,"{\"execute\":\"qmp_capabilities\"}\n")){::close(fd);sock_=~static_cast<uintptr_t>(0);return false;}
 while(read_line_locked(line)){if(line.find("\"return\"")!=std::string::npos)return true;if(line.find("\"error\"")!=std::string::npos)break;}
 ::close(fd);sock_=~static_cast<uintptr_t>(0);return false;
}
bool QmpSession::execute(const std::string& cmd,std::string& resp,uint32_t timeout_ms){
 bool may_have_sent=false;
 {std::lock_guard<std::mutex> lk(*static_cast<std::mutex*>(mu_));
  if(connect_locked(timeout_ms)){
   set_timeouts(static_cast<int>(sock_),timeout_ms);
   size_t sent=0;
   if(send_all(static_cast<int>(sock_),cmd+"\n",sent)){
    may_have_sent=true;std::string line;
    for(int i=0;i<64;++i){
     if(!read_line_locked(line))break;
     if(line.find("\"return\"")!=std::string::npos){resp=line;return true;}
     if(line.find("\"error\"")!=std::string::npos){resp=line;return false;}
    }
   }else{
    may_have_sent=sent>0;
   }
   ::close(static_cast<int>(sock_));sock_=~static_cast<uintptr_t>(0);buf_.clear();
  }}
 // Fall back to the shared socket only when the command was never
 // transmitted on the session socket; after a lost response it may
 // already have executed and must not be sent again.
 if(may_have_sent)return false;
 return QmpUnixClient(fallback_).execute(cmd,resp,timeout_ms);
}
bool QmpSession::capture_screendump_ppm(const std::string& out,std::string& err){
 std::string resp;if(!execute("{\"execute\":\"screendump\",\"arguments\":{\"filename\":\""+json_escape_path(out)+"\",\"device\":\"gfx\",\"head\":0,\"format\":\"ppm\"}}",resp,5000)){err=resp.empty()?"QMP screendump failed":resp;return false;}return true;
}
} // namespace lsm::core
