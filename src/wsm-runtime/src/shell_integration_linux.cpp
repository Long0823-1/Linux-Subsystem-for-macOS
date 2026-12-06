#include "wsm/shell_integration.hpp"
#include "wsm/paths.hpp"
#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <unistd.h>
#include <vector>
namespace wsm::runtime {
namespace fs=std::filesystem;
namespace {
uint32_t be32(const uint8_t*p){return (uint32_t(p[0])<<24)|(uint32_t(p[1])<<16)|(uint32_t(p[2])<<8)|p[3];}
std::string safe_name(std::string s){for(char&c:s)if(c=='/'||c=='\0'||c=='\n')c=' ';while(!s.empty()&&(s.back()==' '||s.back()=='.'))s.pop_back();return s.empty()?"Mac app":s;}
std::string slug(std::string s){for(char&c:s){if(!(std::isalnum((unsigned char)c)||c=='.'||c=='-'||c=='_'))c='-';}return s.empty()?"app":s;}
std::string desktop_escape(std::string s){std::string o;for(char c:s){if(c=='\n'||c=='\r')o+=' ';else o+=c;}return o;}
std::string exec_quote(const std::string& s){std::string o="\"";for(char c:s){if(c=='"'||c=='`'||c=='$'||c=='\\')o+='\\';o+=c;}return o+"\"";}
fs::path exe_dir(){char buf[4096]{};ssize_t n=::readlink("/proc/self/exe",buf,sizeof(buf)-1);if(n<=0)return fs::current_path();return fs::path(std::string(buf,static_cast<size_t>(n))).parent_path();}
std::string launcher_path(){
 fs::path p=exe_dir()/"wsmlaunch";if(fs::exists(p))return p.string();
 p=exe_dir()/"wsm";if(fs::exists(p))return p.string()+" launch";
 return "wsmlaunch";
}
bool write_desktop(const fs::path& file,const std::string& name,const std::string& id,const std::string& icon){
 std::error_code ec;fs::create_directories(file.parent_path(),ec);
 std::ofstream f(file,std::ios::trunc);if(!f)return false;
 std::string launcher=launcher_path();
 f<<"[Desktop Entry]\nType=Application\nVersion=1.0\nName="<<desktop_escape(name)
  <<"\nComment=macOS app via WSM\nExec="<<launcher<<" "<<exec_quote(id)
  <<"\nTerminal=false\nCategories=Utility;\nStartupWMClass=wsm-"<<slug(id)<<"\nX-WSM-Bundle-ID="<<desktop_escape(id)<<"\n";
 if(!icon.empty()&&fs::exists(icon))f<<"Icon="<<icon<<"\n";
 return static_cast<bool>(f);
}
fs::path applications_dir(){return fs::path(core::linux_xdg_dir("XDG_DATA_HOME",".local/share"))/"applications";}
fs::path desktop_dir(){
 const char* xdg=std::getenv("XDG_DESKTOP_DIR");if(xdg&&*xdg)return xdg;
 return fs::path(core::linux_home_dir())/"Desktop";
}
}
bool convert_icns_to_ico(const std::string& icns_path,const std::string& out_path){
 std::ifstream f(icns_path,std::ios::binary);if(!f)return false;
 std::vector<uint8_t> data((std::istreambuf_iterator<char>(f)),std::istreambuf_iterator<char>());
 if(data.size()<8||std::memcmp(data.data(),"icns",4)!=0)return false;
 const uint8_t png_sig[8]={0x89,'P','N','G',0x0D,0x0A,0x1A,0x0A};
 std::vector<uint8_t> best;int best_rank=-1;size_t pos=8;
 while(pos+8<=data.size()){
   const char* tag=reinterpret_cast<const char*>(data.data()+pos);uint32_t len=be32(data.data()+pos+4);
   if(len<8||pos+len>data.size())break;size_t payload_len=len-8;const uint8_t*payload=data.data()+pos+8;
   if(payload_len>8&&std::memcmp(payload,png_sig,8)==0){
     int rank=0;if(!std::memcmp(tag,"ic08",4))rank=4;else if(!std::memcmp(tag,"ic09",4))rank=3;else if(!std::memcmp(tag,"ic07",4))rank=2;else if(!std::memcmp(tag,"ic10",4))rank=1;
     if(rank>best_rank){best_rank=rank;best.assign(payload,payload+payload_len);}
   }
   pos+=len;
 }
 if(best.empty())return false;
 std::error_code ec;fs::create_directories(fs::path(out_path).parent_path(),ec);
 std::ofstream out(out_path,std::ios::binary|std::ios::trunc);if(!out)return false;
 if(fs::path(out_path).extension()==".ico"){
   uint8_t hdr[22]={};hdr[2]=1;hdr[4]=1;hdr[10]=1;hdr[12]=32;uint32_t sz=best.size(),off=22;
   std::memcpy(hdr+14,&sz,4);std::memcpy(hdr+18,&off,4);out.write(reinterpret_cast<const char*>(hdr),sizeof(hdr));
 }
 out.write(reinterpret_cast<const char*>(best.data()),best.size());return out.good();
}
bool create_app_start_menu_shortcut(const std::string& app_name,const std::string& bundle_id,const std::string& icon_path,std::string& out_path){
 std::string file="wsm-"+slug(bundle_id)+".desktop";
 fs::path app_file=applications_dir()/file;
 bool ok=write_desktop(app_file,app_name,bundle_id,icon_path);
 // Also place on Desktop when that directory exists (do not create a Desktop folder unasked).
 std::error_code ec;if(fs::is_directory(desktop_dir(),ec))write_desktop(desktop_dir()/file,app_name,bundle_id,icon_path);
 out_path=app_file.string();return ok;
}
void remove_app_shortcuts(const std::string&,const std::string& bundle_id){
 std::string file="wsm-"+slug(bundle_id)+".desktop";std::error_code ec;
 fs::remove(applications_dir()/file,ec);fs::remove(desktop_dir()/file,ec);
}
bool register_windows_shell_associations(const std::string& wsm_exe_path,std::string& err){
 // Linux equivalent: XDG desktop entry + MIME defaults for dmg/pkg/app bundles.
 fs::path file=applications_dir()/"wsm-open.desktop";
 std::error_code ec;fs::create_directories(file.parent_path(),ec);
 std::ofstream f(file,std::ios::trunc);if(!f){err="cannot write "+file.string();return false;}
 std::string exe=wsm_exe_path.empty()?(exe_dir()/"wsm").string():wsm_exe_path;
 f<<"[Desktop Entry]\nType=Application\nVersion=1.0\nName=WSM Mac App Installer\nExec="<<exec_quote(exe)
  <<" open %f\nTerminal=false\nCategories=Utility;\nMimeType=application/x-apple-diskimage;application/vnd.apple.installer+xml;application/x-macos-app;\nNoDisplay=true\n";
 f.close();
 fs::path mimeapps=fs::path(core::linux_xdg_dir("XDG_CONFIG_HOME",".config"))/"mimeapps.list";
 fs::create_directories(mimeapps.parent_path(),ec);
 std::string existing;{std::ifstream in(mimeapps);existing.assign(std::istreambuf_iterator<char>(in),std::istreambuf_iterator<char>());}
 auto ensure=[&](const std::string& mime){
   std::string line=mime+"=wsm-open.desktop";
   if(existing.find(line)==std::string::npos){
     if(existing.find("[Default Applications]")==std::string::npos)existing+="[Default Applications]\n";
     existing+=line+"\n";
   }
 };
 ensure("application/x-apple-diskimage");ensure("application/vnd.apple.installer+xml");ensure("application/x-macos-app");
 std::ofstream out(mimeapps,std::ios::trunc);if(!out){err="cannot write "+mimeapps.string();return false;}out<<existing;return static_cast<bool>(out);
}
} // namespace wsm::runtime
