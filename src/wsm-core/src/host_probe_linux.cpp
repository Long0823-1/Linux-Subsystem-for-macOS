#include "wsm/host_probe.hpp"
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <sys/ioctl.h>
#include <sys/statvfs.h>
#include <sys/utsname.h>
#include <thread>
#include <unistd.h>
#ifdef __linux__
#include <linux/kvm.h>
#endif
namespace wsm::core {
namespace {
std::string esc(const std::string& s){std::string o;for(char c:s){if(c=='"'||c=='\\'){o+='\\';o+=c;}else if(c=='\n')o+="\\n";else o+=c;}return o;}
std::string read_first(const std::filesystem::path& p){std::ifstream f(p);std::string s;std::getline(f,s);return s;}
uint32_t hex_u32(const std::string& s){try{return static_cast<uint32_t>(std::stoul(s,nullptr,0));}catch(...){return 0;}}
}
WhpxCapabilities probe_whpx(bool){WhpxCapabilities r;r.error_detail="WHPX is Windows-only; Linux uses KVM";return r;}
KvmCapabilities probe_kvm(){
 KvmCapabilities r; r.device_present=std::filesystem::exists("/dev/kvm");
 int fd=::open("/dev/kvm",O_RDWR|O_CLOEXEC);
 if(fd<0){r.error_detail=std::strerror(errno);return r;}
 r.accessible=true;
#ifdef KVM_GET_API_VERSION
 r.api_version=::ioctl(fd,KVM_GET_API_VERSION,0);
 if(r.api_version<0){r.error_detail=std::strerror(errno);r.api_version=0;}
#endif
 ::close(fd); return r;
}
GpuAdapterInfo probe_primary_gpu(){
 GpuAdapterInfo g; namespace fs=std::filesystem; std::error_code ec;
 for(auto& e:fs::directory_iterator("/sys/class/drm",ec)){
   std::string n=e.path().filename().string();
   if(n.rfind("card",0)!=0||n.find('-')!=std::string::npos)continue;
   fs::path dev=e.path()/"device";
   g.vendor_id=hex_u32(read_first(dev/"vendor")); g.device_id=hex_u32(read_first(dev/"device"));
   std::string driver; auto link=fs::read_symlink(dev/"driver",ec); if(!ec)driver=link.filename().string();
   std::ostringstream name; name<<(driver.empty()?"DRM GPU":driver)<<" "<<std::hex<<g.vendor_id<<":"<<g.device_id;
   g.name=name.str(); g.is_discrete=(g.vendor_id==0x1002||g.vendor_id==0x10de);
   // Vulkan ICD presence is evidence of a Vulkan stack, not a device capability proof.
   g.vulkan_supported=fs::exists("/usr/share/vulkan/icd.d")&&!fs::is_empty("/usr/share/vulkan/icd.d",ec);
   break;
 }
 if(g.name.empty())g.name="unknown";
 return g;
}
HostSystemReport probe_host_system(const std::string& root){
 HostSystemReport r; r.wsm_root=root.empty()?resolve_wsm_root():root;
 utsname u{}; if(::uname(&u)==0)r.os_version=std::string(u.sysname)+" "+u.release+" "+u.machine;
 std::ifstream cpu("/proc/cpuinfo"); std::string line;
 while(std::getline(cpu,line)){if(line.rfind("model name",0)==0){auto p=line.find(':');if(p!=std::string::npos){r.cpu_name=line.substr(p+2);break;}}}
 r.logical_cpus=std::thread::hardware_concurrency();
 std::ifstream mem("/proc/meminfo"); std::string k,unit; uint64_t kb=0;
 while(mem>>k>>kb>>unit){if(k=="MemTotal:")r.total_ram_bytes=kb*1024;else if(k=="MemAvailable:")r.avail_ram_bytes=kb*1024;}
 r.whpx=probe_whpx(false); r.kvm=probe_kvm(); r.primary_gpu=probe_primary_gpu();
 std::error_code ec; std::filesystem::create_directories(r.wsm_root,ec);
 struct statvfs sv{}; if(::statvfs(r.wsm_root.c_str(),&sv)==0)r.storage_free_bytes=static_cast<uint64_t>(sv.f_bavail)*sv.f_frsize;
 return r;
}
std::string host_report_to_json(const HostSystemReport& r){
 std::ostringstream o;o<<"{\n  \"os_version\": \""<<esc(r.os_version)<<"\",\n  \"cpu_name\": \""<<esc(r.cpu_name)
 <<"\",\n  \"logical_cpus\": "<<r.logical_cpus<<",\n  \"total_ram_mb\": "<<r.total_ram_bytes/1048576
 <<",\n  \"avail_ram_mb\": "<<r.avail_ram_bytes/1048576<<",\n  \"wsm_root\": \""<<esc(r.wsm_root)
 <<"\",\n  \"storage_free_gb\": "<<r.storage_free_bytes/1073741824
 <<",\n  \"kvm\": {\"device_present\": "<<(r.kvm.device_present?"true":"false")
 <<", \"accessible\": "<<(r.kvm.accessible?"true":"false")<<", \"api_version\": "<<r.kvm.api_version
 <<", \"error_detail\": \""<<esc(r.kvm.error_detail)<<"\"},\n  \"whpx\": {\"partition_create_verified\": false, \"error_detail\": \""<<esc(r.whpx.error_detail)
 <<"\"},\n  \"gpu\": {\"name\": \""<<esc(r.primary_gpu.name)<<"\", \"vendor_id\": "<<r.primary_gpu.vendor_id
 <<", \"device_id\": "<<r.primary_gpu.device_id<<", \"is_discrete\": "<<(r.primary_gpu.is_discrete?"true":"false")
 <<", \"vulkan_supported\": "<<(r.primary_gpu.vulkan_supported?"true":"false")<<"}\n}";
 return o.str();
}
} // namespace wsm::core
