#include "lsm/vm_import.hpp"
#include "lsm/disk_import.hpp"
#include "lsm/setup_options.hpp"
#include <algorithm>
#include <cctype>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <unistd.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#ifndef FICLONE
#define FICLONE 0x40049409
#endif
namespace fs=std::filesystem;
namespace lsm::runtime {
namespace {
std::string esc(const std::string&s){std::string o;for(unsigned char c:s){if(c=='"'||c=='\\'){o+='\\';o+=c;}else if(c=='\n')o+="\\n";else if(c<0x20){char b[8];snprintf(b,sizeof b,"\\u%04x",c);o+=b;}else o+=c;}return o;}
std::string read_file(const fs::path&p){std::ifstream f(p);return {std::istreambuf_iterator<char>(f),std::istreambuf_iterator<char>()};}
std::string trim(std::string s){size_t a=s.find_first_not_of(" \t\r\n"),b=s.find_last_not_of(" \t\r\n");return a==std::string::npos?"":s.substr(a,b-a+1);}
fs::path expand(const std::string&s){if(s=="~"||s.rfind("~/",0)==0){const char*h=getenv("HOME");if(h)return fs::path(h)/s.substr(s.size()>1?2:1);}return s;}
fs::path canon(const fs::path&p){std::error_code ec;auto c=fs::weakly_canonical(fs::absolute(p,ec),ec);return ec?p:c;}
bool inside(const fs::path&p,const fs::path&base){auto a=canon(p).string(),b=canon(base).string();return a==b||a.rfind(b+"/",0)==0;}
std::map<std::string,std::string> toml(const fs::path&p){std::map<std::string,std::string>m;std::istringstream is(read_file(p));std::string l;while(std::getline(is,l)){auto e=l.find('=');if(e==std::string::npos)continue;auto k=trim(l.substr(0,e)),v=trim(l.substr(e+1));if(v.size()>=2&&v.front()=='"'&&v.back()=='"')v=v.substr(1,v.size()-2);if(!k.empty()&&k[0]!='#'&&k[0]!='[')m[k]=v;}return m;}
int toint(const std::map<std::string,std::string>&m,const char*k){auto i=m.find(k);if(i==m.end())return 0;try{return std::stoi(i->second);}catch(...){return 0;}}
std::string get(const std::map<std::string,std::string>&m,const char*k,const std::string&d=""){auto i=m.find(k);return i==m.end()?d:i->second;}
fs::path resolve_ref(const fs::path&dir,const std::string&v){if(v.empty())return {};fs::path p=expand(v);return p.is_absolute()?canon(p):canon(dir/p);}
// A moved/renamed LSM root keeps stale absolute paths in vm.toml (for
// example the system disk under the old root). When the recorded path no
// longer exists, rebase the well-known suffix onto the selected root /
// VM folder instead of reporting the disk as missing.
fs::path rebase_missing(const fs::path&dir,const fs::path&root,const fs::path&ref){
 std::error_code ec;if(ref.empty()||fs::exists(ref,ec))return ref;
 std::string s=ref.string();std::vector<fs::path>cands;
 auto suffix=[&](const char*marker)->std::string{auto i=s.find(marker);return i==std::string::npos?"":s.substr(i+1);};
 if(auto suf=suffix("/runtime/reims-ctl/vms/");!suf.empty()){
   cands.push_back(root/suf);
   cands.push_back(dir.parent_path().parent_path().parent_path()/suf);
 }
 if(auto suf=suffix("/reims-ctl/vms/");!suf.empty())cands.push_back(root/suf);
 if(auto suf=suffix("/vms/");!suf.empty()){
   cands.push_back(root/"runtime"/"reims-ctl"/"vms"/suf.substr(4));
   cands.push_back(dir.parent_path()/suf.substr(4));
 }
 cands.push_back(dir/ref.filename());
 for(auto&c:cands){auto cc=canon(c);if(fs::exists(cc,ec))return cc;}
 return ref;
}
fs::path resolve_ref(const fs::path&dir,const fs::path&root,const std::string&v){
 return rebase_missing(dir,root,resolve_ref(dir,v));
}
bool valid_name(const std::string&s){if(s.empty()||s.size()>63||s[0]=='-'||s[0]=='.'||s.find("..")!=std::string::npos)return false;for(unsigned char c:s)if(!(isalnum(c)||c=='-'||c=='_'||c=='.'))return false;return true;}
bool running_source(const fs::path&dir,const fs::path&disk){
 std::error_code ec;
 for(auto&e:fs::directory_iterator("/proc",ec)){auto n=e.path().filename().string();if(n.empty()||!isdigit((unsigned char)n[0]))continue;if(std::stoi(n)==getpid())continue;std::ifstream f(e.path()/"cmdline",std::ios::binary);std::string c((std::istreambuf_iterator<char>(f)),std::istreambuf_iterator<char>());if(c.find("qemu")!=std::string::npos&&(c.find(dir.string())!=std::string::npos||(!disk.empty()&&c.find(disk.string())!=std::string::npos)))return true;}
 return false;
}
bool skip_file(const fs::path&rel){
 auto n=rel.filename().string();
 if(rel.begin()!=rel.end()&&rel.begin()->string()=="logs")return true;
 auto ends=[&](const char*s){return n.size()>=strlen(s)&&n.substr(n.size()-strlen(s))==s;};
 return ends(".sock")||ends(".pid")||ends(".log")||n.rfind(".lsm-import-",0)==0;
}
uint64_t allocated_bytes(const fs::path&p){
 struct stat st{};std::error_code ec;
 if(::stat(p.c_str(),&st)==0&&st.st_blocks>0)
   return static_cast<uint64_t>(st.st_blocks)*512;
 return fs::file_size(p,ec);
}
bool disk_like(const fs::path&rel){
 std::string n=rel.filename().string();
 for(auto&ch:n)ch=static_cast<char>(tolower((unsigned char)ch));
 auto ends=[&](const char*x){return n.size()>=strlen(x)&&n.substr(n.size()-strlen(x))==x;};
 return ends(".raw")||ends(".img")||ends(".img.gz")||ends(".qcow2")||
        ends(".vmdk")||ends(".vdi")||ends(".vhd")||ends(".vhdx")||
        ends(".iso")||ends(".dmg");
}
VmImportCandidate inspect_one(const fs::path&dir,const fs::path&root){
 VmImportCandidate c;c.path=canon(dir).string();auto t=toml(dir/"vm.toml");
 {
   fs::path d=canon(dir);
   if(d.parent_path().filename()=="vms"&&
      d.parent_path().parent_path().filename()=="reims-ctl"&&
      d.parent_path().parent_path().parent_path().filename()=="runtime")
     c.source_root=d.parent_path().parent_path().parent_path().parent_path().string();
   else {
     std::error_code ec;
     if(fs::is_directory(root/"runtime"/"reims-ctl",ec)||
        fs::is_directory(root/"cache"/"cargo"/"bin",ec))
       c.source_root=canon(root).string();
   }
 }
 c.name=get(t,"name",dir.filename().string());c.profile=get(t,"profile");c.cpus=toint(t,"cpus");c.memory_mib=toint(t,"memory_mib");c.ssh_port=toint(t,"ssh_port");
 std::istringstream ss(read_file(dir/"lsm-settings.conf"));std::string l;while(std::getline(ss,l))if(l.rfind("display_mode=",0)==0)c.display_mode=trim(l.substr(13));
 auto disk=resolve_ref(dir,root,get(t,"disk","disk.qcow2"));c.disk_path=disk.string();
 auto oc=resolve_ref(dir,root,get(t,"opencore","opencore.qcow2"));
 auto code=resolve_ref(dir,root,get(t,"firmware_code","OVMF_CODE.fd"));
 auto vars=resolve_ref(dir,root,get(t,"firmware_vars","OVMF_VARS.fd"));
 auto installer=resolve_ref(dir,root,get(t,"installer"));
 c.agent_iso_mounted=!installer.empty()&&installer.filename()=="lsm-guest-agent.iso";
 std::set<std::string> counted;auto add=[&](const fs::path&p,const char*what,bool required){
   std::error_code ec;if(p.empty()||!fs::is_regular_file(p,ec)){if(required&&c.error.empty())c.error=std::string("missing ")+what+": "+p.string();return false;}
   auto key=canon(p).string();if(counted.insert(key).second)c.total_bytes+=allocated_bytes(p);
   if(!inside(p,dir))c.warnings.push_back(std::string(what)+" is outside the VM folder and will be copied in: "+p.string());
   if(fs::is_symlink(p,ec))c.warnings.push_back(std::string(what)+" is a symlink; its target will be copied.");
   return true;};
 bool disk_ok=add(disk,"system disk",true);
 c.has_opencore=add(oc,"OpenCore image",true);
 c.has_firmware_code=add(code,"OVMF_CODE firmware",true);
 c.has_firmware_vars=add(vars,"OVMF_VARS NVRAM",true);
 if(!installer.empty()&&!c.agent_iso_mounted)add(installer,"installer image",false);
 if(disk_ok){DiskImageInfo di;std::string e;if(disk_inspect(disk.string(),di,e)){c.disk_format=di.format;c.disk_file_bytes=di.file_bytes;c.disk_virtual_bytes=di.virtual_bytes;}else{c.disk_format=get(t,"disk_format");c.warnings.push_back("disk inspect failed: "+e);}}
 std::error_code ec;
 for(auto&e:fs::recursive_directory_iterator(dir,ec)){
   auto rel=fs::relative(e.path(),dir,ec);if(ec)continue;
   if(e.is_symlink(ec)){
     auto target=canon(e.path());
     if(!inside(target,dir)){c.warnings.push_back("external symlink will not be copied: "+rel.string());continue;}
   }
   if(!e.is_regular_file(ec)||skip_file(rel))continue;
   auto key=canon(e.path()).string();
   bool referenced=counted.count(key)!=0;
   // Only what the VM needs is copied: disk/OpenCore/NVRAM/settings.
   // Import intermediates (imported/*.raw etc.), unreferenced disk
   // images and other large unreferenced files stay behind.
   bool in_imported=rel.begin()!=rel.end()&&rel.begin()->string()=="imported";
   if(!referenced&&(in_imported||disk_like(rel)||
                    fs::file_size(e.path(),ec)>(64ull<<20))){
     c.excluded_files++;c.excluded_bytes+=fs::file_size(e.path(),ec);
     continue;
   }
   c.files.push_back(rel.string());
   if(counted.insert(key).second)c.total_bytes+=allocated_bytes(e.path());
 }
 std::sort(c.files.begin(),c.files.end());
 if(c.excluded_files>0)
   c.warnings.push_back(std::to_string(c.excluded_files)+
     " unreferenced file(s) (import intermediates / extra disk images) will not be copied.");
 c.running=running_source(canon(dir),disk);
 if(c.running)c.warnings.push_back("VM appears to be running; stop it before importing.");
 if(!valid_name(c.name)&&c.error.empty())c.error="VM name in vm.toml is not a valid LSM VM name: "+c.name;
 return c;
}
bool copy_one(const fs::path&src,const fs::path&dst,std::string&error){
 std::error_code ec;fs::create_directories(dst.parent_path(),ec);
 int in=::open(src.c_str(),O_RDONLY|O_CLOEXEC);
 if(in<0){error="copy failed: cannot open "+src.string()+": "+std::strerror(errno);return false;}
 struct stat st{};::fstat(in,&st);
 int out=::open(dst.c_str(),O_WRONLY|O_CREAT|O_TRUNC|O_CLOEXEC,0600);
 if(out<0){error="copy failed: cannot create "+dst.string()+": "+std::strerror(errno);::close(in);return false;}
 auto fail=[&](const std::string&why){error="copy failed: "+src.string()+" -> "+dst.string()+": "+why;::close(in);::close(out);std::error_code x;fs::remove(dst,x);return false;};
 // Same filesystem: copy-on-write reflink when supported (no hardlink:
 // the copy never shares writable storage with the source VM).
 bool cloned=::ioctl(out,FICLONE,in)==0;
 if(!cloned){
   // Sparse-aware copy: only allocated extents are written.
   off_t size=st.st_size,pos=0;
   std::vector<char> buf(1<<20);
   while(pos<size){
     off_t data=::lseek(in,pos,SEEK_DATA);
     if(data<0){if(errno==ENXIO)break;data=pos;}
     off_t hole=::lseek(in,data,SEEK_HOLE);
     if(hole<0)hole=size;
     off_t cur=data;
     while(cur<hole){
       ssize_t want=static_cast<ssize_t>(std::min<off_t>(hole-cur,buf.size()));
       ssize_t got=::pread(in,buf.data(),want,cur);
       if(got<=0)return fail(std::strerror(errno));
       ssize_t done=0;
       while(done<got){ssize_t w=::pwrite(out,buf.data()+done,got-done,cur+done);
         if(w<=0)return fail(std::strerror(errno));done+=w;}
       cur+=got;
     }
     pos=hole;
   }
   if(::ftruncate(out,size)!=0)return fail(std::strerror(errno));
 }
 ::fchmod(out,st.st_mode&07777);
 struct timespec ts[2]={st.st_atim,st.st_mtim};::futimens(out,ts);
 if(::close(out)!=0){::close(in);error="copy failed: "+dst.string()+": "+std::strerror(errno);return false;}
 ::close(in);return true;
}
std::string toml_quote(const std::string&s){return "\""+esc(s)+"\"";}
bool rewrite_toml(const fs::path&p,const std::map<std::string,std::string>&set,std::string&error){
 std::istringstream is(read_file(p));std::string l,out;std::set<std::string>done;
 while(std::getline(is,l)){auto e=l.find('=');std::string k=e==std::string::npos?"":trim(l.substr(0,e));
   auto it=set.find(k);
   if(it!=set.end()){done.insert(k);if(!it->second.empty())out+=k+" = "+it->second+"\n";}
   else out+=l+"\n";}
 for(auto&kv:set)if(!done.count(kv.first)&&!kv.second.empty())out+=kv.first+" = "+kv.second+"\n";
 std::ofstream f(p,std::ios::trunc);f<<out;if(!f){error="could not rewrite vm.toml";return false;}return true;
}
} // namespace
bool vm_import_inspect(const std::string&path,std::vector<VmImportCandidate>&out,std::string&error){
 out.clear();fs::path p=canon(expand(path));std::error_code ec;
 if(!fs::is_directory(p,ec)){error="Not a folder: "+path;return false;}
 std::vector<fs::path>dirs;
 if(fs::is_regular_file(p/"vm.toml",ec))dirs.push_back(p);
 else{
   for(auto base:{p/"runtime"/"reims-ctl"/"vms",p/"reims-ctl"/"vms",p/"vms",p}){
     if(!fs::is_directory(base,ec))continue;
     for(auto&e:fs::directory_iterator(base,ec))if(e.is_directory(ec)&&fs::is_regular_file(e.path()/"vm.toml",ec))dirs.push_back(e.path());
     if(!dirs.empty())break;
   }
 }
 if(dirs.empty()){error="No LSM/reims-ctl VM found there (expected a VM folder with vm.toml, or an LSM root containing runtime/reims-ctl/vms).";return false;}
 std::sort(dirs.begin(),dirs.end());dirs.erase(std::unique(dirs.begin(),dirs.end()),dirs.end());
 for(auto&d:dirs)out.push_back(inspect_one(d,p));
 return true;
}
std::string vm_import_candidates_json(const std::vector<VmImportCandidate>&cs){
 std::ostringstream o;o<<"[";
 for(size_t i=0;i<cs.size();++i){auto&c=cs[i];if(i)o<<",";
  o<<"{\"name\":\""<<esc(c.name)<<"\",\"path\":\""<<esc(c.path)<<"\",\"source_root\":\""<<esc(c.source_root)<<"\",\"profile\":\""<<esc(c.profile)
   <<"\",\"cpus\":"<<c.cpus<<",\"memory_mib\":"<<c.memory_mib<<",\"ssh_port\":"<<c.ssh_port
   <<",\"display_mode\":\""<<esc(c.display_mode)<<"\",\"disk_path\":\""<<esc(c.disk_path)
   <<"\",\"disk_format\":\""<<esc(c.disk_format)<<"\",\"disk_file_bytes\":"<<c.disk_file_bytes
   <<",\"disk_virtual_bytes\":"<<c.disk_virtual_bytes<<",\"has_opencore\":"<<(c.has_opencore?"true":"false")
   <<",\"has_firmware_code\":"<<(c.has_firmware_code?"true":"false")<<",\"has_firmware_vars\":"<<(c.has_firmware_vars?"true":"false")
   <<",\"agent_iso_mounted\":"<<(c.agent_iso_mounted?"true":"false")<<",\"running\":"<<(c.running?"true":"false")
   <<",\"total_bytes\":"<<c.total_bytes<<",\"copy_bytes\":"<<c.total_bytes<<",\"excluded_bytes\":"<<c.excluded_bytes<<",\"excluded_files\":"<<c.excluded_files<<",\"error\":\""<<esc(c.error)<<"\",\"files\":[";
  for(size_t j=0;j<c.files.size();++j){if(j)o<<",";o<<"\""<<esc(c.files[j])<<"\"";}
  o<<"],\"warnings\":[";
  for(size_t j=0;j<c.warnings.size();++j){if(j)o<<",";o<<"\""<<esc(c.warnings[j])<<"\"";}
  o<<"]}";
 }
 o<<"]";return o.str();
}
bool vm_write_metadata(const std::string&vm_dir,const std::string&origin,std::string&error,const std::string&source_root){
 fs::path dir=vm_dir;auto t=toml(dir/"vm.toml");
 std::ofstream f(dir/"lsm-vm.json",std::ios::trunc);
 f<<"{\"format\":\"lsm-vm\",\"version\":1,\"name\":\""<<esc(get(t,"name",dir.filename().string()))
  <<"\",\"origin\":\""<<esc(origin)<<"\",\"source_root\":\""<<esc(source_root)<<"\",\"written_epoch\":"<<(long long)std::time(nullptr)
  <<",\"files\":{\"disk\":\""<<esc(fs::path(get(t,"disk","disk.qcow2")).filename().string())<<"\",\"opencore\":\"opencore.qcow2\",\"firmware_code\":\"OVMF_CODE.fd\",\"firmware_vars\":\"OVMF_VARS.fd\",\"config\":\"vm.toml\"}}\n";
 if(!f){error="could not write lsm-vm.json";return false;}return true;
}
bool vm_import_copy(const VmImportCandidate&candidate,const std::string&dest_root,const VmImportOptions&opt,VmImportResult&out,std::string&error){
 out={};out.source=candidate;
 if(!candidate.error.empty()){error=candidate.error;return false;}
 if(candidate.running){error="Source VM appears to be running; stop it before importing.";return false;}
 if(!valid_name(opt.dest_name)){error="Invalid destination VM name: "+opt.dest_name;return false;}
 fs::path src=canon(candidate.path);
 fs::path vms=canon(fs::path(dest_root)/"runtime"/"reims-ctl"/"vms");
 fs::path dest=vms/opt.dest_name;
 if(inside(dest,src)||inside(src,dest)){error="Source and destination VM folders overlap; choose another storage location or VM name.";return false;}
 std::error_code ec;fs::create_directories(vms,ec);
 if(fs::exists(dest,ec)){error="VM '"+opt.dest_name+"' already exists; it was not modified. Choose another VM name.";return false;}
 // A VM folder alone cannot boot: reims-ctl/QEMU/prebuilt assets live in
 // the source LSM root. Carry them into the destination root (symlinks,
 // existing destination entries win) before copying the VM, otherwise
 // the import would register a VM that cannot start.
 {
   RuntimeAssetsStatus assets;
   if(!ensure_reims_runtime_assets(dest_root,candidate.source_root,opt.progress,
                                   assets,error))
     return false;
 }
 if(!disk_check_free_space(vms.string(),candidate.total_bytes+(64ull<<20),error))return false;
 fs::path tmp=vms/("."+opt.dest_name+".importing."+std::to_string(getpid()));
 fs::remove_all(tmp,ec);fs::create_directories(tmp,ec);
 auto fail=[&](const std::string&e){error=e;std::error_code x;fs::remove_all(tmp,x);return false;};
 auto t=toml(src/"vm.toml");
 // candidate.disk_path is already rebased for a moved/renamed root.
 auto disk=candidate.disk_path.empty()
   ? resolve_ref(src,src,get(t,"disk","disk.qcow2"))
   : canon(fs::path(candidate.disk_path));
 auto oc=resolve_ref(src,src,get(t,"opencore","opencore.qcow2"));
 auto code=resolve_ref(src,src,get(t,"firmware_code","OVMF_CODE.fd"));
 auto vars=resolve_ref(src,src,get(t,"firmware_vars","OVMF_VARS.fd"));
 auto installer=resolve_ref(src,src,get(t,"installer"));
 // Copy VM-folder files (configs, licenses, metadata, small extras).
 for(auto&rel:candidate.files){
   fs::path from=src/rel;
   if(canon(from)==disk||canon(from)==oc||canon(from)==code||canon(from)==vars)continue;
   if(!copy_one(from,tmp/rel,error))return fail(error);
 }
 if(!copy_one(oc,tmp/"opencore.qcow2",error))return fail(error);
 if(!copy_one(code,tmp/"OVMF_CODE.fd",error))return fail(error);
 if(!copy_one(vars,tmp/"OVMF_VARS.fd",error))return fail(error);
 // System disk: an LSM VM disk is copied as-is, never converted.
 std::string disk_ext=disk.extension().string();
 if(disk_ext.empty())disk_ext=".qcow2";
 std::string disk_name="disk"+disk_ext;
 if(!copy_one(disk,tmp/disk_name,error))return fail(error);
 std::string installer_value;
 if(!installer.empty()&&installer.filename()!="lsm-guest-agent.iso"&&fs::is_regular_file(installer,ec)){
   std::string fn="installer"+installer.extension().string();
   if(!copy_one(installer,tmp/fn,error))return fail(error);
   installer_value=(dest/fn).string();
 }
 std::map<std::string,std::string>set;
 set["name"]=toml_quote(opt.dest_name);
 set["disk"]=toml_quote((dest/disk_name).string());
 set["disk_format"]=toml_quote(candidate.disk_format.empty()?"qcow2":candidate.disk_format);
 set["opencore"]=toml_quote("opencore.qcow2");
 set["opencore_format"]=toml_quote("qcow2");
 set["firmware_code"]=toml_quote("OVMF_CODE.fd");
 set["firmware_vars"]=toml_quote("OVMF_VARS.fd");
 set["installer"]=installer_value.empty()?"":toml_quote(installer_value);
 if(opt.cpus>0)set["cpus"]=std::to_string(opt.cpus);
 if(opt.memory_mib>0)set["memory_mib"]=std::to_string(opt.memory_mib);
 if(opt.ssh_port>0)set["ssh_port"]=std::to_string(opt.ssh_port);
 if(!rewrite_toml(tmp/"vm.toml",set,error))return fail(error);
 std::string display=!opt.display_mode.empty()?opt.display_mode:candidate.display_mode;
 if(display=="window"||display=="desktop"){
   std::ofstream f(tmp/"lsm-settings.conf",std::ios::trunc);f<<"display_mode="<<display<<"\n";
 }
 if(!vm_write_metadata(tmp.string(),"vm-import",error,candidate.source_root))return fail(error);
 // Verify the copy before publishing it.
 DiskImageInfo di;std::string e;
 if(!disk_inspect((tmp/disk_name).string(),di,e))return fail("copied disk failed verification: "+e);
 if(!disk_inspect((tmp/"opencore.qcow2").string(),di,e))return fail("copied OpenCore image failed verification: "+e);
 auto nt=toml(tmp/"vm.toml");
 if(get(nt,"name")!=opt.dest_name)return fail("copied vm.toml verification failed");
 if(fs::exists(dest,ec))return fail("VM '"+opt.dest_name+"' appeared during import; destination was not overwritten.");
 fs::rename(tmp,dest,ec);
 if(ec)return fail("could not publish imported VM: "+ec.message());
 out.dest_dir=dest.string();
 out.note="Copied the LSM VM as-is without disk conversion (disk, OpenCore/SMBIOS, OVMF/NVRAM, vm.toml settings"
          +std::string(display.empty()?"":", display mode")+
          (candidate.agent_iso_mounted?", agent-ISO mount state":"")+
          "). The source VM was not modified.";
 return true;
}

namespace {
uint64_t tree_allocated(const fs::path& p, std::set<std::string>& seen) {
  std::error_code ec;
  fs::path c = canon(p);
  if (!seen.insert(c.string()).second) return 0;
  if (fs::is_regular_file(c, ec)) return allocated_bytes(c);
  uint64_t total = 0;
  if (fs::is_directory(c, ec))
    for (auto& e : fs::directory_iterator(c, ec))
      total += tree_allocated(e.path(), seen);
  return total;
}
uint64_t runtime_allocated(const fs::path& root) {
  std::set<std::string> seen;
  uint64_t total = 0;
  const fs::path assets[] = {
      fs::path("runtime/reims-ctl/qemu"),
      fs::path("runtime/reims-ctl/prebuilt"),
      fs::path("runtime/reims-ctl/ambrosia"),
      fs::path("runtime/reims-ctl/install.toml"),
      fs::path("cache/cargo/bin/reims-ctl"),
      fs::path("cache/cargo/bin/reims-util"),
      fs::path("cache/cargo/bin/reims-restore"),
  };
  for (auto& rel : assets) total += tree_allocated(root / rel, seen);
  return total;
}
bool copy_tree_deref(const fs::path& src, const fs::path& dst,
                     std::set<std::string>& seen, std::string& error) {
  std::error_code ec;
  fs::path c = canon(src);
  if (!fs::exists(c, ec)) return true;
  if (fs::is_regular_file(c, ec)) return copy_one(c, dst, error);
  if (!fs::is_directory(c, ec)) return true;
  if (!seen.insert(c.string()).second) return true;
  fs::create_directories(dst, ec);
  for (auto& e : fs::directory_iterator(c, ec)) {
    if (!copy_tree_deref(e.path(), dst / e.path().filename(), seen, error))
      return false;
  }
  return true;
}
uint64_t free_bytes_near(fs::path p) {
  std::error_code ec;
  while (!p.empty() && !fs::exists(p, ec)) p = p.parent_path();
  auto sp = fs::space(p.empty() ? fs::path(".") : p, ec);
  return ec ? 0 : sp.available;
}
bool find_export_candidate(const std::string& root, const std::string& name,
                           VmImportCandidate& found, std::string& error) {
  std::vector<VmImportCandidate> cands;
  if (!vm_import_inspect(root, cands, error)) return false;
  for (auto& c : cands)
    if (c.name == name || fs::path(c.path).filename().string() == name) {
      found = c;
      return true;
    }
  error = "VM not found: " + name;
  return false;
}
}  // namespace

bool vm_export_inspect(const std::string& root, const std::string& name,
                       const std::string& dest_parent, bool include_runtime,
                       VmExportInfo& out, std::string& error) {
  out = {};
  out.name = name;
  out.include_runtime = include_runtime;
  error.clear();
  if (!valid_name(name)) {
    error = "Invalid VM name: " + name;
    out.error = error;
    return false;
  }
  VmImportCandidate c;
  if (!find_export_candidate(root, name, c, error)) {
    out.error = error;
    return false;
  }
  out.source_dir = c.path;
  out.running = c.running;
  out.warnings = c.warnings;
  if (!c.error.empty()) {
    error = c.error;
    out.error = error;
    return false;
  }
  fs::path parent = canon(expand(dest_parent));
  if (dest_parent.empty()) {
    error = "Choose a destination folder for the export.";
    out.error = error;
    return false;
  }
  out.dest_parent = parent.string();
  out.dest_dir = (parent / (name + ".lsm-vm")).string();
  std::error_code ec;
  if (fs::exists(fs::path(out.dest_dir), ec)) {
    error = "Export destination already exists and was not modified: " +
            out.dest_dir + ". Choose another folder.";
    out.error = error;
    return false;
  }
  if (inside(fs::path(out.dest_dir), fs::path(c.path)) ||
      inside(fs::path(c.path), fs::path(out.dest_dir))) {
    error = "Export destination overlaps the source VM; choose another folder.";
    out.error = error;
    return false;
  }
  out.required_bytes = c.total_bytes + (64ull << 20);
  if (include_runtime) out.required_bytes += runtime_allocated(fs::path(root));
  out.free_bytes = free_bytes_near(parent);
  if (out.running)
    out.warnings.push_back(
        "VM is running; stop it before exporting so the disk copy is consistent.");
  if (out.free_bytes < out.required_bytes) {
    error = "Not enough free space for export: need about " +
            std::to_string(out.required_bytes) + " bytes, destination has " +
            std::to_string(out.free_bytes) + " bytes free.";
    out.error = error;
    return false;
  }
  return true;
}

bool vm_export_copy(const std::string& root, const std::string& name,
                    const std::string& dest_parent,
                    const VmExportOptions& options,
                    const std::function<void(const std::string&)>& progress,
                    VmExportResult& out, std::string& error) {
  out = {};
  out.name = name;
  auto report = [&progress](const std::string& line) {
    if (progress) progress(line);
  };
  if (options.include_runtime) {
    RuntimeAssetsStatus assets;
    if (!ensure_reims_runtime_assets(root, "", progress, assets, error))
      return false;
  }
  VmExportInfo info;
  if (!vm_export_inspect(root, name, dest_parent, options.include_runtime,
                         info, error))
    return false;
  if (info.running) {
    error = "VM '" + name +
            "' is running; stop it before exporting so the disk copy is "
            "consistent. The source VM was not modified.";
    return false;
  }
  VmImportCandidate c;
  if (!find_export_candidate(root, name, c, error)) return false;
  fs::path parent = info.dest_parent;
  fs::path dest = info.dest_dir;
  fs::path tmp = parent / ("." + name + ".exporting." +
                           std::to_string(getpid()));
  std::error_code ec;
  fs::create_directories(parent, ec);
  fs::remove_all(tmp, ec);
  fs::path vm_dest = tmp / "runtime/reims-ctl/vms" / name;
  fs::create_directories(vm_dest, ec);
  auto fail = [&](const std::string& e) {
    error = e;
    std::error_code x;
    fs::remove_all(tmp, x);
    return false;
  };
  fs::path src = c.path;
  auto t = toml(src / "vm.toml");
  auto disk = canon(fs::path(c.disk_path));
  auto oc = resolve_ref(src, fs::path(root), get(t, "opencore", "opencore.qcow2"));
  auto code = resolve_ref(src, fs::path(root), get(t, "firmware_code", "OVMF_CODE.fd"));
  auto vars = resolve_ref(src, fs::path(root), get(t, "firmware_vars", "OVMF_VARS.fd"));
  auto installer = resolve_ref(src, fs::path(root), get(t, "installer"));
  report("Copying VM '" + name + "' (disk copied as-is, no conversion)");
  for (auto& rel : c.files) {
    fs::path from = src / rel;
    if (canon(from) == disk || canon(from) == oc || canon(from) == code ||
        canon(from) == vars)
      continue;
    if (!copy_one(from, vm_dest / rel, error)) return fail(error);
  }
  if (!copy_one(oc, vm_dest / "opencore.qcow2", error)) return fail(error);
  if (!copy_one(code, vm_dest / "OVMF_CODE.fd", error)) return fail(error);
  if (!copy_one(vars, vm_dest / "OVMF_VARS.fd", error)) return fail(error);
  std::string disk_ext = disk.extension().string();
  if (disk_ext.empty()) disk_ext = ".qcow2";
  std::string disk_name = "disk" + disk_ext;
  report("Copying system disk " + disk_name);
  if (!copy_one(disk, vm_dest / disk_name, error)) return fail(error);
  std::string installer_value;
  if (!installer.empty() && installer.filename() != "lsm-guest-agent.iso" &&
      fs::is_regular_file(installer, ec)) {
    std::string fn = "installer" + installer.extension().string();
    if (!copy_one(installer, vm_dest / fn, error)) return fail(error);
    installer_value =
        (dest / "runtime/reims-ctl/vms" / name / fn).string();
  }
  std::map<std::string, std::string> set;
  set["name"] = toml_quote(name);
  set["disk"] = toml_quote(
      (dest / "runtime/reims-ctl/vms" / name / disk_name).string());
  set["disk_format"] =
      toml_quote(c.disk_format.empty() ? "qcow2" : c.disk_format);
  set["opencore"] = toml_quote("opencore.qcow2");
  set["opencore_format"] = toml_quote("qcow2");
  set["firmware_code"] = toml_quote("OVMF_CODE.fd");
  set["firmware_vars"] = toml_quote("OVMF_VARS.fd");
  set["installer"] = installer_value.empty() ? "" : toml_quote(installer_value);
  if (!rewrite_toml(vm_dest / "vm.toml", set, error)) return fail(error);
  if (!vm_write_metadata(vm_dest.string(), "vm-export", error, root))
    return fail(error);
  {
    // reims-ctl registry so the export is usable as an LSM root as-is.
    fs::path registry = tmp / "xdg-config/reims-ctl/vms.toml";
    fs::create_directories(registry.parent_path(), ec);
    std::ofstream f(registry, std::ios::trunc);
    f << "[[vm]]\nname = \"" << esc(name) << "\"\ndir = \""
      << esc((dest / "runtime/reims-ctl/vms" / name).string()) << "\"\n";
    if (!f) return fail("could not write export VM registry");
  }
  if (options.include_runtime) {
    report("Copying reims runtime components into the export");
    const fs::path assets[] = {
        fs::path("runtime/reims-ctl/qemu"),
        fs::path("runtime/reims-ctl/prebuilt"),
        fs::path("runtime/reims-ctl/ambrosia"),
        fs::path("runtime/reims-ctl/install.toml"),
        fs::path("cache/cargo/bin/reims-ctl"),
        fs::path("cache/cargo/bin/reims-util"),
        fs::path("cache/cargo/bin/reims-restore"),
    };
    for (auto& rel : assets) {
      std::set<std::string> seen;
      if (!copy_tree_deref(fs::path(root) / rel, tmp / rel, seen, error))
        return fail(error);
    }
    auto missing = missing_reims_runtime_assets(tmp.string());
    if (!missing.empty())
      return fail("Exported runtime is incomplete; missing: " + missing[0]);
  }
  DiskImageInfo di;
  std::string e;
  if (!disk_inspect((vm_dest / disk_name).string(), di, e))
    return fail("exported disk failed verification: " + e);
  if (!disk_inspect((vm_dest / "opencore.qcow2").string(), di, e))
    return fail("exported OpenCore image failed verification: " + e);
  if (fs::exists(dest, ec))
    return fail("Export destination appeared during export and was not "
                "overwritten: " +
                dest.string());
  fs::rename(tmp, dest, ec);
  if (ec) return fail("could not publish export: " + ec.message());
  out.dest_dir = dest.string();
  out.copied_bytes = info.required_bytes;
  out.warnings = info.warnings;
  report("Export complete: " + dest.string());
  return true;
}

bool vm_delete_inspect(const std::string&root,const std::string&name,
                       VmDeleteInfo&out,std::string&error){
 out={};out.name=name;error.clear();
 if(!valid_name(name)){error="Invalid VM name: "+name;out.error=error;return false;}
 fs::path vms=fs::path(root)/"runtime"/"reims-ctl"/"vms";
 fs::path dir=vms/name;
 out.path=dir.string();
 std::error_code ec;
 auto st=fs::symlink_status(dir,ec);
 if(ec||!fs::exists(st)){error="VM not found: "+name;out.error=error;return false;}
 if(fs::is_symlink(st)){
   error="Refusing to delete VM '"+name+"': its folder is a symlink ("+
         dir.string()+"); remove the link manually if that is intended.";
   out.error=error;return false;
 }
 if(!fs::is_directory(st)){error="VM path is not a folder: "+dir.string();out.error=error;return false;}
 // The VM folder must be a direct child of the canonical VMs directory.
 fs::path canon_vms=fs::canonical(vms,ec);
 if(ec){error="Could not resolve the VMs folder: "+vms.string();out.error=error;return false;}
 fs::path canon_dir=fs::canonical(dir,ec);
 if(ec||canon_dir.parent_path()!=canon_vms||canon_dir.filename()!=name){
   error="Refusing to delete VM '"+name+"': it is not a direct child of "+canon_vms.string()+".";
   out.error=error;return false;
 }
 out.path=canon_dir.string();
 auto t=toml(dir/"vm.toml");
 auto disk=resolve_ref(dir,fs::path(root),get(t,"disk","disk.qcow2"));
 auto check_ref=[&](const fs::path&ref,const char*what){
   if(!ref.empty()&&fs::exists(ref,ec)&&!inside(ref,canon_dir))
     out.warnings.push_back(std::string(what)+" is outside the VM folder and will be preserved: "+ref.string());
 };
 check_ref(disk,"System disk");
 check_ref(resolve_ref(dir,fs::path(root),get(t,"opencore","opencore.qcow2")),"OpenCore image");
 check_ref(resolve_ref(dir,fs::path(root),get(t,"firmware_code","OVMF_CODE.fd")),"OVMF_CODE firmware");
 check_ref(resolve_ref(dir,fs::path(root),get(t,"firmware_vars","OVMF_VARS.fd")),"OVMF_VARS NVRAM");
 check_ref(resolve_ref(dir,fs::path(root),get(t,"installer")),"Installer image");
 // Allocated size inside the folder only. Directory symlinks are not
 // followed (recursive_directory_iterator does not descend into them
 // without follow_directory_symlink), and symlink entries count only
 // their own lstat size, never their target's.
 auto add_allocated=[&](const fs::path&path){
   struct stat lst{};
   if(::lstat(path.c_str(),&lst)!=0)return;
   if(lst.st_blocks>0)out.total_bytes+=static_cast<uint64_t>(lst.st_blocks)*512;
   else if(S_ISREG(lst.st_mode)||S_ISLNK(lst.st_mode))
     out.total_bytes+=static_cast<uint64_t>(lst.st_size);
 };
 add_allocated(canon_dir);
 for(auto&e:fs::recursive_directory_iterator(canon_dir,ec)){
   add_allocated(e.path());
   if(e.is_symlink(ec)){
     auto target=canon(e.path());
     if(!inside(target,canon_dir))
       out.warnings.push_back("Symlink will be removed without touching its target: "+
                              fs::relative(e.path(),canon_dir,ec).string()+" -> "+target.string());
   }
 }
 out.running=running_source(canon_dir,disk);
 return true;
}
bool vm_delete(const std::string&root,const std::string&name,
               const std::string&confirm_name,VmDeleteInfo&out,
               std::string&error){
 if(confirm_name!=name){
   error="Deletion was not confirmed: type the VM name exactly ('"+name+"') to delete it.";
   return false;
 }
 if(!vm_delete_inspect(root,name,out,error))return false;
 if(out.running){
   error="VM '"+name+"' is running; stop it before deleting.";
   return false;
 }
 fs::path dir=out.path;
 fs::path trash=dir.parent_path()/("."+name+".deleting."+
   std::to_string(static_cast<long long>(std::time(nullptr)))+"."+
   std::to_string(getpid()));
 std::error_code ec;
 if(fs::exists(fs::symlink_status(trash,ec))){
   error="Could not delete VM '"+name+"': temporary path already exists: "+trash.string();
   return false;
 }
 fs::rename(dir,trash,ec);
 if(ec){
   error="Could not delete VM '"+name+"': could not move its folder aside: "+ec.message();
   return false;
 }
 // remove_all removes symlink entries themselves; it does not follow
 // them into their targets.
 fs::remove_all(trash,ec);
 if(ec||fs::exists(fs::symlink_status(trash,ec))){
   std::error_code back_ec;
   if(!fs::exists(fs::symlink_status(dir,back_ec))){
     fs::rename(trash,dir,back_ec);
     if(!back_ec){
       error="Could not delete VM '"+name+"': "+ec.message()+
             ". The VM folder was restored unchanged.";
       return false;
     }
   }
   error="Could not fully delete VM '"+name+"': "+ec.message()+
         ". Remaining files are at "+trash.string()+"; remove that folder manually.";
   return false;
 }
 return true;
}
} // namespace lsm::runtime
