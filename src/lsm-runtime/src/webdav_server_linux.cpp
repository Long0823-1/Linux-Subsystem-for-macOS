#include "lsm/webdav_server.hpp"
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <arpa/inet.h>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <ctime>
#include <fstream>
#include <map>
#include <netinet/in.h>
#include <sstream>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
namespace lsm::runtime {
namespace fs=std::filesystem;
namespace {
bool send_all(int s,const std::string& d){size_t o=0;while(o<d.size()){ssize_t n=::send(s,d.data()+o,d.size()-o,MSG_NOSIGNAL);if(n<=0)return false;o+=static_cast<size_t>(n);}return true;}
std::string url_decode(const std::string& s){std::string o;for(size_t i=0;i<s.size();++i){if(s[i]=='%'&&i+2<s.size()&&std::isxdigit((unsigned char)s[i+1])&&std::isxdigit((unsigned char)s[i+2])){o+=static_cast<char>(std::stoi(s.substr(i+1,2),nullptr,16));i+=2;}else if(s[i]=='+')o+=' ';else o+=s[i];}return o;}
std::string xml_escape(const std::string& s){std::string o;for(char c:s){if(c=='&')o+="&amp;";else if(c=='<')o+="&lt;";else if(c=='>')o+="&gt;";else if(c=='"')o+="&quot;";else o+=c;}return o;}
std::string home_dir(){const char*h=std::getenv("HOME");return h&&*h?h:"/tmp";}
bool safe_join(const fs::path& base,const std::string& rel,fs::path& out){
 std::error_code ec;fs::path b=fs::canonical(base,ec);if(ec)return false;
 fs::path t=fs::weakly_canonical(b/fs::path(rel),ec);if(ec)return false;
 // Resolve symlinks in the existing part so a link inside the share
 // cannot escape it; the non-existing tail is appended afterwards.
 fs::path existing=t;std::vector<fs::path> tail;
 while(!existing.empty()&&!fs::exists(existing,ec)){tail.push_back(existing.filename());existing=existing.parent_path();}
 fs::path resolved=fs::canonical(existing,ec);if(ec)return false;
 for(auto it=tail.rbegin();it!=tail.rend();++it)resolved/=*it;
 std::string bs=b.string(),ts=resolved.string();
 if(ts!=bs&&ts.rfind(bs+"/",0)!=0)return false;out=resolved;return true;
}
std::string url_encode_segment(const std::string& s){std::string o;const char*hex="0123456789ABCDEF";
 for(unsigned char c:s){if(std::isalnum(c)||c=='-'||c=='_'||c=='.'||c=='~')o+=static_cast<char>(c);
  else{o+='%';o+=hex[c>>4];o+=hex[c&15];}}return o;}
std::string http_date(std::time_t t){char b[64];std::tm tm{};gmtime_r(&t,&tm);
 std::strftime(b,sizeof(b),"%a, %d %b %Y %H:%M:%S GMT",&tm);return b;}
std::string iso_date(std::time_t t){char b[64];std::tm tm{};gmtime_r(&t,&tm);
 std::strftime(b,sizeof(b),"%Y-%m-%dT%H:%M:%SZ",&tm);return b;}
std::time_t mtime_of(const fs::path& p){std::error_code ec;auto ft=fs::last_write_time(p,ec);
 if(ec)return std::time(nullptr);
 return std::chrono::system_clock::to_time_t(std::chrono::system_clock::now()+
   std::chrono::duration_cast<std::chrono::system_clock::duration>(ft-fs::file_time_type::clock::now()));}
thread_local std::string tls_method,tls_path,tls_depth;
void share_log(const std::string& method,const std::string& path,int code,const std::string& depth){
 const char* lg=std::getenv("LSM_SHARE_LOG");if(!lg||!*lg)return;
 size_t second=path.find('/',1);
 std::ofstream(lg,std::ios::app)<<method<<" "<<(second==std::string::npos?"/":path.substr(second))
   <<" -> "<<code<<" depth="<<depth<<"\n";
}
void respond(int s,int code,const std::string& body,const std::string& type="text/plain; charset=utf-8",const std::string& extra=""){
 const char* reason=code==200?"OK":code==201?"Created":code==204?"No Content":code==207?"Multi-Status":
   code==403?"Forbidden":code==404?"Not Found":code==405?"Method Not Allowed":code==409?"Conflict":"Error";
 share_log(tls_method,tls_path,code,tls_depth);
 std::ostringstream o;o<<"HTTP/1.1 "<<code<<" "<<reason<<"\r\nServer: LSM\r\nDAV: 1,2\r\nMS-Author-Via: DAV\r\nContent-Length: "<<body.size()<<"\r\nContent-Type: "<<type<<"\r\n"<<extra<<"\r\n"<<body;send_all(s,o.str());
}
}
WebDavServer::WebDavServer(uint16_t port,std::string token):port_(port),token_(std::move(token)){}
void WebDavServer::set_shares(const std::string& token,std::vector<Share> shares){
 std::lock_guard<std::mutex> lk(shares_mu_);shares_by_token_[token]=std::move(shares);
}
void WebDavServer::clear_shares(const std::string& token){
 std::lock_guard<std::mutex> lk(shares_mu_);shares_by_token_.erase(token);
}
WebDavServer::~WebDavServer(){stop();}
bool WebDavServer::start(std::string& err){
 if(running_)return true;
 int fd=::socket(AF_INET,SOCK_STREAM|SOCK_CLOEXEC,0);if(fd<0){err=std::strerror(errno);return false;}
 int one=1;setsockopt(fd,SOL_SOCKET,SO_REUSEADDR,&one,sizeof(one));
 sockaddr_in a{};a.sin_family=AF_INET;a.sin_port=htons(port_);a.sin_addr.s_addr=htonl(INADDR_LOOPBACK);
 if(::bind(fd,reinterpret_cast<sockaddr*>(&a),sizeof(a))!=0||::listen(fd,32)!=0){err=std::strerror(errno);::close(fd);return false;}
 listen_=static_cast<uintptr_t>(fd);running_=true;acceptor_=std::thread(&WebDavServer::accept_loop,this);return true;
}
void WebDavServer::stop(){
 if(!running_.exchange(false))return;
 if(listen_!=~static_cast<uintptr_t>(0)){::shutdown(static_cast<int>(listen_),SHUT_RDWR);::close(static_cast<int>(listen_));listen_=~static_cast<uintptr_t>(0);}
 if(acceptor_.joinable())acceptor_.join();
}
void WebDavServer::accept_loop(){
 while(running_){int c=::accept(static_cast<int>(listen_),nullptr,nullptr);if(c<0){if(running_)std::this_thread::sleep_for(std::chrono::milliseconds(50));continue;}
  clients_++;std::thread([this,c]{serve(static_cast<uintptr_t>(c));clients_--;}).detach();}
}
void WebDavServer::serve(uintptr_t sockv){
 int s=static_cast<int>(sockv);timeval tv{30,0};setsockopt(s,SOL_SOCKET,SO_RCVTIMEO,&tv,sizeof(tv));
 std::string conn_buf;
 // macOS mount_webdav reuses one connection; serve keep-alive requests
 // until the client closes instead of one request per connection.
 while(true){
 std::map<std::string,std::string> headers;std::error_code ec;
 std::string req=conn_buf;conn_buf.clear();char buf[8192];size_t header_end=std::string::npos;
 while(req.size()<65536&&(header_end=req.find("\r\n\r\n"))==std::string::npos){ssize_t n=::recv(s,buf,sizeof(buf),0);if(n<=0){::close(s);return;}req.append(buf,static_cast<size_t>(n));}
 if(header_end==std::string::npos){respond(s,431,"headers too large");::close(s);return;}
 std::istringstream hs(req.substr(0,header_end));std::string method,raw_path,version;hs>>method>>raw_path>>version;
 size_t content_length=0;std::string line;
 while(std::getline(hs,line)){auto p=line.find(':');if(p==std::string::npos)continue;
  std::string k=line.substr(0,p),v=line.substr(p+1);
  std::transform(k.begin(),k.end(),k.begin(),[](unsigned char c){return std::tolower(c);});
  size_t b=v.find_first_not_of(" \t\r");headers[k]=b==std::string::npos?"":v.substr(b,v.find_last_not_of(" \t\r")-b+1);
  if(k=="content-length"){try{content_length=std::stoull(v);}catch(...){}}}
 if(headers["expect"].find("100")!=std::string::npos)
   send_all(s,"HTTP/1.1 100 Continue\r\n\r\n");
 std::string body=req.substr(header_end+4);
 while(body.size()<content_length){ssize_t n=::recv(s,buf,std::min(sizeof(buf),content_length-body.size()),0);if(n<=0)break;body.append(buf,static_cast<size_t>(n));}
 if(body.size()>content_length){conn_buf=body.substr(content_length);body.resize(content_length);}
 auto process=[&](){
 if(!enabled_){respond(s,403,"WebDAV sharing is disabled");return;}
 std::string path=url_decode(raw_path.substr(0,raw_path.find('?')));
 tls_method=method;tls_path=path;tls_depth=headers["depth"];
 if(const char* lg=std::getenv("LSM_SHARE_LOG");lg&&*lg){
   std::ofstream o(lg,std::ios::app);o<<"REQ "<<method<<" depth="<<headers["depth"]
     <<" ua="<<headers["user-agent"]<<" body="<<body.substr(0,500)<<"\n";}
 // First segment is the per-VM token. Only that token's mappings
 // are visible; the legacy global token keeps the home share.
 std::string token=path.size()>1?path.substr(1,path.find('/',1)-1):"";
 std::vector<Share> shares;
 {std::lock_guard<std::mutex> lk(shares_mu_);
  auto it=shares_by_token_.find(token);
  if(it!=shares_by_token_.end())shares=it->second;
  else if(token==token_)shares={{"home",home_dir(),false}};
  else {respond(s,403,"invalid token");return;}}
 std::string prefix="/"+token;
 std::string rel=path.size()>prefix.size()?path.substr(prefix.size()+1):"";
 if(rel=="Linux"||rel.rfind("Linux/",0)==0){
   prefix+="/Linux";rel=rel.size()>6?rel.substr(6):"";
 }
 fs::path target;bool is_root=rel.empty();bool read_only=false;
 if(!is_root){
   std::string share_name=rel.substr(0,rel.find('/'));
   const Share* share=nullptr;
   for(auto&sh:shares)if(sh.name==share_name)share=&sh;
   if(!share){respond(s,404,"unknown share");return;}
   read_only=share->read_only;
   std::string sub=rel.size()>share_name.size()?rel.substr(share_name.size()+1):"";
   if(!safe_join(share->host_path,sub,target)){respond(s,403,"path escapes share");return;}
 }
 std::string base_name=target.filename().string();
 if(base_name.rfind("._",0)==0||base_name==".DS_Store"){
   // Finder probes .DS_Store/._* constantly; GET/PROPFIND must 404
   // or WebDAVFS loops treating the empty 204 as an existing file.
   respond(s,(method=="PUT"||method=="LOCK")?201:
             (method=="DELETE"||method=="UNLOCK")?204:404,"");return;}
 if(method=="OPTIONS"){respond(s,200,"","text/plain","Allow: OPTIONS, PROPFIND, PROPPATCH, GET, HEAD, PUT, DELETE, MKCOL, COPY, MOVE, LOCK, UNLOCK\r\n");return;}
 if(method=="UNLOCK"){respond(s,204,"");return;}
 if(method=="LOCK"){
   // Advisory only (one user, one Mac); macOS needs DAV class 2 to mount read-write.
   std::string tok="opaquelocktoken:lsm-"+std::to_string(static_cast<long long>(std::time(nullptr)));
   std::string x="<?xml version=\"1.0\" encoding=\"utf-8\"?><D:prop xmlns:D=\"DAV:\"><D:lockdiscovery><D:activelock>"
     "<D:locktype><D:write/></D:locktype><D:lockscope><D:exclusive/></D:lockscope><D:depth>0</D:depth>"
     "<D:timeout>Second-3600</D:timeout><D:locktoken><D:href>"+tok+"</D:href></D:locktoken>"
     "</D:activelock></D:lockdiscovery></D:prop>";
   if(!is_root&&!read_only&&!fs::exists(target,ec)&&fs::is_directory(target.parent_path(),ec))
     std::ofstream(target,std::ios::binary|std::ios::app);
   respond(s,200,x,"application/xml; charset=utf-8","Lock-Token: <"+tok+">\r\n");return;}
 if(method=="PROPPATCH"){
   std::string x="<?xml version=\"1.0\" encoding=\"utf-8\"?><D:multistatus xmlns:D=\"DAV:\"><D:response><D:href>"+
     xml_escape(raw_path)+"</D:href><D:propstat><D:prop/><D:status>HTTP/1.1 200 OK</D:status></D:propstat></D:response></D:multistatus>";
   respond(s,207,x,"application/xml; charset=utf-8");return;}
 if(method=="PROPFIND"){
   bool children=headers["depth"]!="0";
   std::ostringstream x;x<<"<?xml version=\"1.0\" encoding=\"utf-8\"?><D:multistatus xmlns:D=\"DAV:\">";
   auto item=[&](const std::string& href,const std::string& name,const fs::path& p,bool quota){
     bool dir=fs::is_directory(p,ec)||p==fs::path("LSM-Linux");
     uint64_t size=dir?0:fs::file_size(p,ec);std::time_t mt=mtime_of(p);
     x<<"<D:response><D:href>"<<xml_escape(href)<<"</D:href><D:propstat><D:prop><D:displayname>"<<xml_escape(name)
      <<"</D:displayname><D:resourcetype>"<<(dir?"<D:collection/>":"")<<"</D:resourcetype>"
      <<"<D:getlastmodified>"<<http_date(mt)<<"</D:getlastmodified>"
      <<"<D:creationdate>"<<iso_date(mt)<<"</D:creationdate>";
     if(!dir)x<<"<D:getcontentlength>"<<size<<"</D:getcontentlength>"
              <<"<D:getcontenttype>application/octet-stream</D:getcontenttype>"
              <<"<D:getetag>\""<<std::hex<<(static_cast<uint64_t>(mt)^(size<<20))<<std::dec<<"\"</D:getetag>";
     if(quota){auto sp=fs::space(p,ec);if(!ec)
       x<<"<D:quota-available-bytes>"<<sp.available<<"</D:quota-available-bytes>"
        <<"<D:quota-used-bytes>"<<(sp.capacity-sp.free)<<"</D:quota-used-bytes>"
        <<"<D:quota>"<<sp.available<<"</D:quota>"
        <<"<D:quotaused>"<<(sp.capacity-sp.free)<<"</D:quotaused>";}
     x<<"<D:supportedlock><D:lockentry><D:lockscope><D:exclusive/></D:lockscope>"
        "<D:locktype><D:write/></D:locktype></D:lockentry></D:supportedlock><D:lockdiscovery/>"
        "</D:prop><D:status>HTTP/1.1 200 OK</D:status></D:propstat></D:response>";
   };
   if(is_root){item(prefix+"/","Linux",fs::path(home_dir()),true);
     if(children)for(auto&sh:shares)if(fs::is_directory(sh.host_path,ec))
       item(prefix+"/"+url_encode_segment(sh.name)+"/",sh.name,fs::path(sh.host_path),true);}
   else{
     if(!fs::exists(target,ec)){respond(s,404,"not found");return;}
     bool dir=fs::is_directory(target,ec);
     std::string self=prefix+"/"+url_encode_segment(rel.substr(0,rel.find('/')));
     std::string rest=rel.size()>rel.find('/')+1&&rel.find('/')!=std::string::npos?rel.substr(rel.find('/')+1):"";
     for(size_t i=0;i<rest.size();){size_t j=rest.find('/',i);if(j==std::string::npos)j=rest.size();
       if(j>i)self+="/"+url_encode_segment(rest.substr(i,j-i));i=j+1;}
     if(dir)self+="/";
     item(self,base_name.empty()?rel:base_name,target,rest.empty());
     if(children&&dir)for(auto&e:fs::directory_iterator(target,ec)){
       std::string n=e.path().filename().string();
       if(n.rfind("._",0)==0||n==".DS_Store")continue;
       item(self+url_encode_segment(n)+(e.is_directory(ec)?"/":""),n,e.path(),false);
     }
   }
   x<<"</D:multistatus>";respond(s,207,x.str(),"application/xml; charset=utf-8");::close(s);return;
 }
 if(is_root){respond(s,405,"share root is read-only");return;}
 if(read_only&&(method=="PUT"||method=="DELETE"||method=="MKCOL"||method=="MOVE")){
   respond(s,403,"shared folder is read-only");return;}
 if(method=="GET"||method=="HEAD"){
   if(!fs::is_regular_file(target,ec)){respond(s,404,"not found");return;}
   std::ifstream f(target,std::ios::binary);std::string data((std::istreambuf_iterator<char>(f)),std::istreambuf_iterator<char>());
   respond(s,200,method=="HEAD"?"":data,"application/octet-stream");::close(s);return;
 }
 if(method=="PUT"){
   fs::create_directories(target.parent_path(),ec);std::ofstream f(target,std::ios::binary|std::ios::trunc);
   if(!f){respond(s,500,"cannot write");return;}f.write(body.data(),body.size());respond(s,201,"");::close(s);return;
 }
 if(method=="DELETE"){bool ok=fs::remove_all(target,ec)>0;respond(s,ok?204:404,"");return;}
 if(method=="MKCOL"){bool ok=fs::create_directories(target,ec);respond(s,ok?201:405,"");return;}
 if(method=="MOVE"||method=="COPY"){
   std::string dest=headers["destination"];
   size_t scheme=dest.find("://");
   if(scheme!=std::string::npos){size_t sl=dest.find('/',scheme+3);dest=sl==std::string::npos?"/":dest.substr(sl);}
   dest=url_decode(dest);
   if(dest.rfind(prefix+"/",0)!=0){respond(s,403,"destination outside share");return;}
   std::string drel=dest.substr(prefix.size()+1);
   std::string dshare=drel.substr(0,drel.find('/'));const Share* dsh=nullptr;
   for(auto&sh:shares)if(sh.name==dshare)dsh=&sh;
   if(!dsh||dsh->read_only){respond(s,403,"destination read-only");return;}
   fs::path dtarget;std::string dsub=drel.size()>dshare.size()?drel.substr(dshare.size()+1):"";
   if(dsub.empty()||!safe_join(dsh->host_path,dsub,dtarget)){respond(s,403,"bad destination");return;}
   if(!fs::exists(target,ec)){respond(s,404,"not found");return;}
   bool existed=fs::exists(dtarget,ec);
   if(existed&&headers["overwrite"]=="F"){respond(s,412,"destination exists");return;}
   if(existed)fs::remove_all(dtarget,ec);ec.clear();
   if(method=="MOVE")fs::rename(target,dtarget,ec);
   else fs::copy(target,dtarget,fs::copy_options::recursive|fs::copy_options::overwrite_existing,ec);
   respond(s,ec?409:(existed?204:201),"");::close(s);return;
 }
 respond(s,405,"method not allowed");
 };
 process();
 if(headers["connection"]=="close")break;
 }
 ::close(s);
}
} // namespace lsm::runtime
