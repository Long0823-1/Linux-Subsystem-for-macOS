#include "lsm/webdav_server.hpp"
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <arpa/inet.h>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <fstream>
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
 std::error_code ec;fs::path b=fs::weakly_canonical(base,ec);if(ec)return false;
 fs::path t=fs::weakly_canonical(b/fs::path(rel),ec);if(ec)return false;
 std::string bs=b.string(),ts=t.string();if(ts!=bs&&ts.rfind(bs+"/",0)!=0)return false;out=t;return true;
}
void respond(int s,int code,const std::string& body,const std::string& type="text/plain; charset=utf-8",const std::string& extra=""){
 std::ostringstream o;o<<"HTTP/1.1 "<<code<<" X\r\nContent-Length: "<<body.size()<<"\r\nContent-Type: "<<type<<"\r\nDAV: 1, 2\r\nConnection: close\r\n"<<extra<<"\r\n"<<body;send_all(s,o.str());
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
 int s=static_cast<int>(sockv);timeval tv{10,0};setsockopt(s,SOL_SOCKET,SO_RCVTIMEO,&tv,sizeof(tv));
 std::string req;char buf[8192];size_t header_end=std::string::npos;
 while(req.size()<65536&&(header_end=req.find("\r\n\r\n"))==std::string::npos){ssize_t n=::recv(s,buf,sizeof(buf),0);if(n<=0){::close(s);return;}req.append(buf,static_cast<size_t>(n));}
 if(header_end==std::string::npos){respond(s,431,"headers too large");::close(s);return;}
 std::istringstream hs(req.substr(0,header_end));std::string method,raw_path,version;hs>>method>>raw_path>>version;
 size_t content_length=0;std::string line;while(std::getline(hs,line)){auto p=line.find(':');if(p==std::string::npos)continue;std::string k=line.substr(0,p);std::transform(k.begin(),k.end(),k.begin(),[](unsigned char c){return std::tolower(c);});if(k=="content-length"){try{content_length=std::stoull(line.substr(p+1));}catch(...){}}}
 std::string body=req.substr(header_end+4);
 while(body.size()<content_length){ssize_t n=::recv(s,buf,std::min(sizeof(buf),content_length-body.size()),0);if(n<=0)break;body.append(buf,static_cast<size_t>(n));}
 if(!enabled_){respond(s,403,"WebDAV sharing is disabled");::close(s);return;}
 std::string path=url_decode(raw_path.substr(0,raw_path.find('?')));
 // First segment is the per-VM token. Only that token's mappings
 // are visible; the legacy global token keeps the home share.
 std::string token=path.size()>1?path.substr(1,path.find('/',1)-1):"";
 std::vector<Share> shares;
 {std::lock_guard<std::mutex> lk(shares_mu_);
  auto it=shares_by_token_.find(token);
  if(it!=shares_by_token_.end())shares=it->second;
  else if(token==token_)shares={{"home",home_dir(),false}};
  else {respond(s,403,"invalid token");::close(s);return;}}
 std::string prefix="/"+token;
 std::string rel=path.size()>prefix.size()?path.substr(prefix.size()+1):"";
 fs::path target;bool is_root=rel.empty();bool read_only=false;
 if(!is_root){
   std::string share_name=rel.substr(0,rel.find('/'));
   const Share* share=nullptr;
   for(auto&sh:shares)if(sh.name==share_name)share=&sh;
   if(!share){respond(s,404,"unknown share");::close(s);return;}
   read_only=share->read_only;
   std::string sub=rel.size()>share_name.size()?rel.substr(share_name.size()+1):"";
   if(!safe_join(share->host_path,sub,target)){respond(s,403,"path escapes share");::close(s);return;}
 }
 std::string base_name=target.filename().string();
 if(base_name.rfind("._",0)==0||base_name==".DS_Store"){respond(s,204,"");::close(s);return;}
 std::error_code ec;
 if(method=="OPTIONS"){respond(s,200,"","text/plain","Allow: OPTIONS, PROPFIND, GET, HEAD, PUT, DELETE, MKCOL\r\n");::close(s);return;}
 if(method=="PROPFIND"){
   std::ostringstream x;x<<"<?xml version=\"1.0\" encoding=\"utf-8\"?><D:multistatus xmlns:D=\"DAV:\">";
   auto item=[&](const std::string& href,const fs::path& p){
     bool dir=is_root||fs::is_directory(p,ec);uint64_t size=dir?0:fs::file_size(p,ec);
     x<<"<D:response><D:href>"<<xml_escape(href)<<"</D:href><D:propstat><D:prop><D:displayname>"<<xml_escape(p.filename().string())
      <<"</D:displayname><D:resourcetype>"<<(dir?"<D:collection/>":"")<<"</D:resourcetype>";
     if(!dir)x<<"<D:getcontentlength>"<<size<<"</D:getcontentlength>";
     x<<"</D:prop><D:status>HTTP/1.1 200 OK</D:status></D:propstat></D:response>";
   };
   if(is_root){item(prefix+"/",fs::path("LSM-Linux"));
     for(auto&sh:shares)if(fs::is_directory(sh.host_path,ec))
       item(prefix+"/"+sh.name+"/",fs::path(sh.name));}
   else{
     if(!fs::exists(target,ec)){respond(s,404,"not found");::close(s);return;}
     item(raw_path,target);
     if(fs::is_directory(target,ec))for(auto&e:fs::directory_iterator(target,ec)){
       std::string href=raw_path;if(href.empty()||href.back()!='/')href+='/';href+=e.path().filename().string();item(href,e.path());
     }
   }
   x<<"</D:multistatus>";respond(s,207,x.str(),"application/xml; charset=utf-8");::close(s);return;
 }
 if(is_root){respond(s,405,"share root is read-only");::close(s);return;}
 if(read_only&&(method=="PUT"||method=="DELETE"||method=="MKCOL")){
   respond(s,403,"shared folder is read-only");::close(s);return;}
 if(method=="GET"||method=="HEAD"){
   if(!fs::is_regular_file(target,ec)){respond(s,404,"not found");::close(s);return;}
   std::ifstream f(target,std::ios::binary);std::string data((std::istreambuf_iterator<char>(f)),std::istreambuf_iterator<char>());
   respond(s,200,method=="HEAD"?"":data,"application/octet-stream");::close(s);return;
 }
 if(method=="PUT"){
   fs::create_directories(target.parent_path(),ec);std::ofstream f(target,std::ios::binary|std::ios::trunc);
   if(!f){respond(s,500,"cannot write");::close(s);return;}f.write(body.data(),body.size());respond(s,201,"");::close(s);return;
 }
 if(method=="DELETE"){bool ok=fs::remove_all(target,ec)>0;respond(s,ok?204:404,"");::close(s);return;}
 if(method=="MKCOL"){bool ok=fs::create_directories(target,ec);respond(s,ok?201:405,"");::close(s);return;}
 respond(s,405,"method not allowed");::close(s);
}
} // namespace lsm::runtime
