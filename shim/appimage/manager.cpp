#include <unistd.h>
#include <sys/stat.h>
#include <sys/file.h>
#include <sys/wait.h>
#include <sys/utsname.h>
#include <signal.h>
#include <fcntl.h>
#include <dlfcn.h>
#include <gnu/libc-version.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <vector>
#include <set>
#include <map>
#include <iomanip>
#include <chrono>
#include <thread>
#include <algorithm>
#include <cerrno>
#include <initializer_list>
#include <optional>
#include "../../patches/steamvr/pipewire_metadata.hpp"
#include "../../patches/steamvr/room_setup_exit.hpp"
#include "../../runtime/vr_profile.hpp"
#include "../../runtime/profile_protocol.hpp"
#include "../version.hpp"
#include "../gpu_launch.hpp"
#include "../steam_launch.hpp"
#include "../subprocess.hpp"
#include "../third_party/nlohmann/json.hpp"
#include "../third_party/picosha2/picosha2.h"
namespace fs=std::filesystem;using json=nlohmann::json;
static fs::path selfPath(){char p[4096];auto n=readlink("/proc/self/exe",p,sizeof(p)-1);if(n<0)throw std::runtime_error("Cannot locate manager");p[n]=0;return p;}
static fs::path home(){const char*h=getenv("HOME");if(!h)throw std::runtime_error("HOME unset");return h;}
static fs::path xdg(const char*key,const fs::path&fallback){const char*v=getenv(key);return v&&*v?fs::path(v):fallback;}
static fs::path config(){return xdg("XDG_CONFIG_HOME",home()/".config")/"wmr-gpu-bridge";}
static fs::path state(){return xdg("XDG_STATE_HOME",home()/".local/state")/"wmr-gpu-bridge";}
static fs::path prefix(){const char*p=getenv("WMR_BRIDGE_PREFIX");return p&&*p?fs::path(p):home()/".local";}
static fs::path manifestPath(){return xdg("XDG_DATA_HOME",prefix()/"share")/"vulkan/implicit_layer.d/wmr_gpu_bridge.json";}
static fs::path libraryDirectory(){return prefix()/"lib/wmr-gpu-bridge"/MUXLESS_VR_BRIDGE_VERSION;}
static json managedManifest(const fs::path&libdir){
 auto layer=[&](const char*name,const char*library,const char*api,const char*version,
                 const char*enable,const char*disable,const char*description){
  return json{{"name",name},{"type","GLOBAL"},{"library_path",(libdir/library).string()},
              {"api_version",api},{"implementation_version",version},{"description",description},
              {"functions",{{"vkNegotiateLoaderLayerInterfaceVersion","vkNegotiateLoaderLayerInterfaceVersion"}}},
              {"enable_environment",{{enable,"1"}}},{"disable_environment",{{disable,"1"}}}};
 };
 // The upload repair must only observe compositor submissions, not the bridge's private transfers.
 return {{"file_format_version","1.2.0"},{"layers",json::array({
  layer("VK_LAYER_MUXLESS_steamvr_patches","libsteamvr_runtime_patches.so","1.3.0","2",
        "MUXLESS_STEAMVR_PATCHES","DISABLE_MUXLESS_STEAMVR_PATCHES","Independent SteamVR repairs with operation checks"),
  layer("VK_LAYER_MUXLESS_bridge","libmuxless_vr_bridge.so","1.4.0","3",
        "V3_ENABLE_LAYER","DISABLE_MUXLESS_VR_BRIDGE","Muxless VR Bridge display transport")
 })}};
}
static std::string read(const fs::path&p){std::ifstream f(p,std::ios::binary);return std::string(std::istreambuf_iterator<char>(f),{});}
// Missing: empty. Unreadable or corrupt: an error naming the file, never a silent {}.
static json readJson(const fs::path&p){
 if(fs::symlink_status(p).type()==fs::file_type::not_found)return json::object();
 std::ifstream f(p,std::ios::binary);std::string text(std::istreambuf_iterator<char>(f),{});
 json value=json::parse(text,nullptr,false);
 if(!f.is_open()||f.bad()||value.is_discarded())throw std::runtime_error("Cannot read "+p.string()+": unreadable or not valid JSON");
 return value;
}
// Atomic and durable: a same-directory temporary is synced, renamed over the
// target, and the directory synced. Keeps an existing target's mode, or applies
// `mode` (new files: 0666 less umask); writes through a symlink so the link
// survives. With `expected`, refuses if the target changed since it was read.
static void write(const fs::path&target,const std::string&data,const std::string*expected=nullptr,mode_t mode=0){
 const auto p=fs::is_symlink(fs::symlink_status(target))?fs::canonical(target):target;
 fs::create_directories(p.parent_path());
 struct stat st{};const bool existing=!stat(p.c_str(),&st);
 auto tmp=p;tmp+=".wmr-"+std::to_string(getpid());fs::remove(tmp);
 const int fd=open(tmp.c_str(),O_WRONLY|O_CREAT|O_EXCL|O_CLOEXEC,mode?mode:0666);
 if(fd<0)throw std::runtime_error("Cannot stage "+p.string());
 try{
  for(size_t done=0;done<data.size();){const auto n=::write(fd,data.data()+done,data.size()-done);if(n<0&&errno==EINTR)continue;if(n<=0)throw std::runtime_error("Cannot write "+p.string());done+=size_t(n);}
  if((mode?fchmod(fd,mode):existing?fchmod(fd,st.st_mode&07777):0)||fsync(fd))throw std::runtime_error("Cannot write "+p.string());
  if(expected&&read(p)!=*expected)throw std::runtime_error(p.string()+" changed concurrently; quit Steam and SteamVR, then retry");
  fs::rename(tmp,p);
 }catch(...){close(fd);std::error_code ec;fs::remove(tmp,ec);throw;}
 close(fd);
 const int directory=open(p.parent_path().c_str(),O_RDONLY|O_DIRECTORY|O_CLOEXEC);
 if(directory>=0){fsync(directory);close(directory);}
}
static std::string digest(const fs::path&p){std::ifstream f(p,std::ios::binary);if(!f)throw std::runtime_error("Cannot hash "+p.string());return picosha2::hash256_hex_string(std::istreambuf_iterator<char>(f),std::istreambuf_iterator<char>());}
static std::pair<int,std::string> command(const std::vector<std::string>&args){return boundedCommand(args);}
static std::vector<int> processes(const std::string&name,const fs::path&proc="/proc"){std::vector<int>out;std::error_code ec;for(auto&e:fs::directory_iterator(proc,ec)){auto id=e.path().filename().string();if(id.empty()||id.find_first_not_of("0123456789")!=std::string::npos)continue;struct stat st{};if(stat(e.path().c_str(),&st)||st.st_uid!=getuid())continue;if(gpuLaunch::processNamed(e.path(),name)&&!gpuLaunch::zombieProcess(e.path()))out.push_back(std::stoi(id));}return out;}
static std::vector<std::string> lex(const std::string&s){std::vector<std::string>v;size_t i=0;while(i<s.size()){if(isspace((unsigned char)s[i])){i++;continue;}if(s[i]=='/'&&i+1<s.size()&&s[i+1]=='/'){while(i<s.size()&&s[i]!='\n')i++;continue;}if(s[i]=='{'||s[i]=='}'){v.push_back(s.substr(i++,1));continue;}std::string t;if(s[i]=='"'){i++;while(i<s.size()&&s[i]!='"'){if(s[i]=='\\'&&i+1<s.size())i++;t+=s[i++];}if(i<s.size())i++;}else{while(i<s.size()&&!isspace((unsigned char)s[i])&&s[i]!='{'&&s[i]!='}')t+=s[i++];}v.push_back(t);}return v;}
static json parseVdf(const std::vector<std::string>&v,size_t&i){json o=json::object();while(i<v.size()){if(v[i]=="}"){i++;break;}auto key=v[i++];if(i>=v.size())break;if(v[i]=="{"){i++;o[key]=parseVdf(v,i);}else o[key]=v[i++];}return o;}
static json vdf(const fs::path&p){auto tokens=lex(read(p));size_t index=0;return parseVdf(tokens,index);}
static fs::path appDir(){const char*p=getenv("APPDIR");if(p&&*p&&fs::exists(fs::path(p)/"payload.json"))return p;auto self=selfPath();if(fs::exists(self.parent_path().parent_path().parent_path()/"payload.json"))return self.parent_path().parent_path().parent_path();return self.parent_path();}
static fs::path probePath(){auto bundled=appDir()/"usr/bin/muxless-vr-bridge-probe";if(fs::exists(bundled))return bundled;return selfPath().parent_path()/"muxless-vr-bridge-probe";}
// SteamVR's own registry. Missing: nothing registered. Unparseable: left untouched.
struct OpenVrPaths {fs::path file;std::string text,error;json value=json::object();bool present=false;};
static OpenVrPaths readOpenVr(){
 OpenVrPaths o;o.file=xdg("XDG_CONFIG_HOME",home()/".config")/"openvr/openvrpaths.vrpath";
 o.present=fs::symlink_status(o.file).type()!=fs::file_type::not_found;if(!o.present)return o;
 o.text=read(o.file);o.value=json::parse(o.text,nullptr,false);
 if(o.value.is_discarded()||!o.value.is_object()||(o.value.contains("external_drivers")&&!o.value["external_drivers"].is_array())){
  o.error="Cannot parse "+o.file.string();o.value=json::object();
 }
 return o;
}
struct Discovery {fs::path steamvr,oasis,openvr;std::string openvrError;std::set<fs::path>steamRoots,libraries;};
static Discovery discover(){Discovery d;const auto openvr=readOpenVr();d.openvr=openvr.file;d.openvrError=openvr.error;const auto&paths=openvr.value;
 if(paths.contains("runtime"))for(auto&p:paths["runtime"])if(p.is_string()&&fs::exists(fs::path(p.get<std::string>())/"bin/linux64/vrcompositor")){d.steamvr=p.get<std::string>();break;}
 if(paths.contains("external_drivers"))for(auto&p:paths["external_drivers"])if(p.is_string()&&fs::exists(fs::path(p.get<std::string>())/"bin/linux64/driver_oasis.so")){d.oasis=p.get<std::string>();break;}
 for(auto root:{home()/".local/share/Steam",home()/".steam/root",home()/".steam/steam",xdg("XDG_DATA_HOME",home()/".local/share")/"Steam"})if(fs::exists(root/"steamapps")){root=fs::weakly_canonical(root);d.steamRoots.insert(root);d.libraries.insert(root);auto libraries=vdf(root/"steamapps/libraryfolders.vdf");if(libraries.contains("libraryfolders"))for(auto it=libraries["libraryfolders"].begin();it!=libraries["libraryfolders"].end();++it){if(it.value().is_object()&&it.value().contains("path"))d.libraries.insert(it.value()["path"].get<std::string>());}}
 const std::vector<std::pair<std::string,fs::path*>> apps={{"250820",&d.steamvr},{"3824490",&d.oasis}};
 for(auto root:d.libraries)for(const auto&pair:apps)if(pair.second->empty()){auto app=vdf(root/"steamapps"/(std::string("appmanifest_")+pair.first+".acf"));if(app.contains("AppState")&&app["AppState"].contains("installdir"))*pair.second=root/"steamapps/common"/app["AppState"]["installdir"].get<std::string>();}
 if(const char*p=getenv("WMR_STEAMVR_PATH"))d.steamvr=p;
 if(const char*p=getenv("WMR_OASIS_PATH"))d.oasis=p;
 return d;
}
static void check(json&report,const std::string&name,const std::string&level,const std::string&detail){report["checks"].push_back({{"name",name},{"level",level},{"detail",detail}});}
// Headset USB/tracking drivers belong to SteamVR's driver stack, not to the
// cross-GPU display bridge. Oasis discovery is informational only.
static void reportHeadsetDriver(json&report,const Discovery&d){
 bool present=!d.oasis.empty()&&fs::exists(d.oasis/"bin/linux64/driver_oasis.so");
 if(present)check(report,"Oasis (WMR driver)","ok",d.oasis.string()+"; not a bridge dependency");
 else check(report,"headset driver","ok","Use your headset's SteamVR driver; Oasis is not required by the bridge");
}
static json doctor(){auto d=discover();json r={{"schema",1},{"version",MUXLESS_VR_BRIDGE_VERSION},{"checks",json::array()},{"paths",{{"steamvr",d.steamvr.string()},{"oasis",d.oasis.string()},{"openvr",d.openvr.string()},{"manifest",manifestPath().string()},{"logs",(state()/"runs").string()}}}};
 if(!d.openvrError.empty())check(r,"OpenVR paths","warn",d.openvrError+"; the installer leaves it untouched");
 gpuLaunch::Plan renderGpu{};
 try{renderGpu=gpuLaunch::detect(probePath());auto wrongSteam=gpuLaunch::incompatible(gpuLaunch::steamProcesses(renderGpu));r["render_gpu"]={{"name",renderGpu.name},{"selector",renderGpu.selector},{"device_uuid",renderGpu.uuid},{"driver",renderGpu.driver},{"system_driver_discovery",renderGpu.systemDrivers},{"discovery",renderGpu.discovery}};check(r,"render GPU","ok",renderGpu.name+"; "+renderGpu.selector);check(r,"Steam GPU selection",wrongSteam.empty()?"ok":"warn",wrongSteam.empty()?"No incompatible Steam client found; launch with wmr-gpu-bridge --steam":"Steam PID(s) "+wrongSteam+" use a different or unverified GPU selection; fully exit Steam and use wmr-gpu-bridge --steam");}catch(const std::exception&e){check(r,"render GPU","error",e.what());}
 struct utsname machine{};uname(&machine);check(r,"architecture",std::string(machine.machine)=="x86_64"?"ok":"error",machine.machine);int libcMajor=0,libcMinor=0;sscanf(gnu_get_libc_version(),"%d.%d",&libcMajor,&libcMinor);check(r,"glibc",(libcMajor>2||(libcMajor==2&&libcMinor>=28))?"ok":"error",std::string(gnu_get_libc_version())+" (requires 2.28 or newer)");
 reportHeadsetDriver(r,d);std::vector<const char*>libraries={"libvulkan.so.1","libwayland-client.so.0","libdrm.so.2"};
 for(const char*library:libraries){void*handle=dlopen(library,RTLD_LAZY|RTLD_LOCAL);check(r,library,handle?"ok":"error",handle?"host library available":std::string("missing: ")+dlerror());if(handle)dlclose(handle);}
 bool steamvr=!d.steamvr.empty()&&fs::exists(d.steamvr/"bin/linux64/vrcompositor");check(r,"SteamVR",steamvr?"ok":"error",steamvr?d.steamvr.string():"Install SteamVR or set WMR_STEAMVR_PATH to its installation directory");check(r,"native Steam",d.steamRoots.empty()?"warn":"ok",d.steamRoots.empty()?"native Steam paths not found; sandboxed Steam is not validated":"library folders discovered");
 if(fs::exists(probePath())){auto output=command({probePath().string(),renderGpu.systemDrivers?"--sharing-system":"--sharing"});try{
   r["vulkan"]=json::parse(output.second);
   if(output.first||!r["vulkan"].contains("devices"))throw std::runtime_error(output.second);
   const auto&missingInstanceExtensions=r["vulkan"]["missing_instance_extensions"];
   if(!missingInstanceExtensions.empty())check(r,"SteamVR Vulkan display extensions","warn","Missing instance extensions: "+missingInstanceExtensions.dump());
   for(const auto&gpu:r["vulkan"]["devices"]){
    if(gpu.value("device_uuid",std::string())!=renderGpu.uuid)continue;
    const auto&missing=gpu["missing_extensions"];
    if(!missing.empty())check(r,"render GPU Vulkan extensions","warn","Missing device extensions: "+missing.dump());
    const bool syncFileExport=gpu.value("sync_fd_export",false);
    check(r,"render GPU sync-file export",syncFileExport?"ok":"warn",syncFileExport?"Binary SYNC_FD export advertised; frame transfer and iGPU scanout are checked with the headset DRM lease":"Binary SYNC_FD export not advertised");
    break;
   }
  }catch(...){check(r,"Vulkan probe","error",output.second.substr(0,1500));}
  if(getenv("WAYLAND_DISPLAY")){auto wayland=command({probePath().string(),"--wayland"});try{r["wayland"]=json::parse(wayland.second);unsigned leases=r["wayland"].value("drm_lease_globals",0);check(r,"Wayland DRM leasing",leases?"ok":"warn",std::to_string(leases)+" lease-device globals; headset lease is verified only during SteamVR");}catch(...){check(r,"Wayland probe","warn",wayland.second.substr(0,500));}}else check(r,"display session","warn","WAYLAND_DISPLAY absent; tested presentation path is Wayland DRM leasing");
 }else check(r,"capability probe","error","probe executable missing");
 return r;
}
static std::vector<fs::path> runs(){std::vector<fs::path>v;std::error_code ec;if(!fs::exists(state()/"runs"))return v;for(auto&e:fs::directory_iterator(state()/"runs",ec))if(e.is_directory()&&!e.is_symlink()&&fs::exists(e.path()/"run.json"))v.push_back(e.path());std::sort(v.begin(),v.end(),[](const fs::path&a,const fs::path&b){return fs::last_write_time(a/"run.json")>fs::last_write_time(b/"run.json");});return v;}
// SVR-010 runs inside vrserver, which never loads Vulkan layers. SteamVR loads
// registered drivers into vrserver, so the package registers one inert driver
// as the vehicle for vrserver repairs (see patches/steamvr/vrserver_driver.cpp).
static constexpr const char*vrserverDriverName="muxless_steamvr_patches";
static fs::path vrserverDriverDirectory(const fs::path&libdir){return libdir/"steamvr-driver"/vrserverDriverName;}
static json runtimeStatus(const fs::path&proc="/proc"){
 auto list=runs();auto candidates=processes("vrcompositor",proc);
 const auto mapping=" "+(libraryDirectory()/"libmuxless_vr_bridge.so").string()+"\n";
 bool loaded=false,unreadable=false,inactive=false;int pid=0;
 for(int candidate:candidates){
  const auto process=proc/std::to_string(candidate);
  std::ifstream file(process/"maps");
  if(!file){unreadable=true;if(!pid)pid=candidate;continue;}
  std::string maps(std::istreambuf_iterator<char>(file),{});
  if(!pid)pid=candidate;
  if(maps.find(mapping)==std::string::npos)continue;
  std::ifstream environment(process/"environ",std::ios::binary);
  if(!environment){unreadable=true;continue;}
  bool enabled=false,transport=false,output=false,disabled=false;
  for(std::string entry;std::getline(environment,entry,'\0');){
   enabled|=entry=="V3_ENABLE_LAYER=1";
   if(entry.rfind("V3_TRANSPORT=",0)==0){
    const auto mode=entry.substr(sizeof("V3_TRANSPORT=")-1);
    transport=mode=="auto"||mode=="copy"||mode=="ace"||mode=="direct"||mode=="peer";
   }
   output|=entry=="V3_OUTPUT=headset"||entry=="V3_OUTPUT=desktop";
   disabled|=entry=="DISABLE_MUXLESS_VR_BRIDGE=1";
  }
  if(environment.bad()){unreadable=true;continue;}
  if(enabled&&transport&&output&&!disabled){loaded=true;pid=candidate;break;}
  inactive=true;pid=candidate;
 }
 std::string status=loaded?"loaded":inactive?"not_activated":candidates.empty()?"not_running":unreadable?"unverified":"not_loaded";
 std::string detail=loaded?"Managed bridge mapped with the activation environment. Check the bridge startup log for scanout readiness":
  inactive?"Managed bridge mapped without the active V3 launch configuration; check SteamVR launch integration":
  candidates.empty()?"SteamVR compositor is not running; start SteamVR and retry --verify --runtime":
  unreadable?"Linux did not allow the compositor mappings or environment to be read; activation is unverified":
  "Compositor found, but the installed bridge is not mapped; check SteamVR launch integration";
 // The repair carriers load independently of the bridge: the layer into the
 // compositor, the server driver into vrserver.
 const auto carrier=[&](const char*name,const fs::path&library){
  const auto found=processes(name,proc);
  if(found.empty())return "not_running";
  std::ifstream file(proc/std::to_string(found.front())/"maps");
  if(!file)return "unverified";
  const std::string maps(std::istreambuf_iterator<char>(file),{});
  return maps.find(" "+library.string()+"\n")==std::string::npos?"not_loaded":"loaded";
 };
 const auto repairs=json{{"compositor_layer",carrier("vrcompositor",libraryDirectory()/"libsteamvr_runtime_patches.so")},
  {"vrserver_driver",carrier("vrserver",vrserverDriverDirectory(libraryDirectory())/"bin/linux64/driver_muxless_steamvr_patches.so")}};
 return {{"state",status},{"pid",pid},{"session",list.empty()?"":list[0].string()},{"detail",detail},{"repairs",repairs}};
}

static bool under(const fs::path&p,const fs::path&root){auto relative=fs::weakly_canonical(p).lexically_relative(fs::weakly_canonical(root));return !relative.empty()&&*relative.begin()!="..";}
// True when any GPU driver advertises a named VR power profile.
static bool vrProfileAdvertised(){
 std::error_code ec;
 for(const auto&node:fs::directory_iterator("/sys/class/drm",ec)){
  if(node.path().filename().string().rfind("renderD",0))continue;
  std::ifstream file(node.path()/"device/pp_power_profile_mode");
  if(vrProfile::parse({std::istreambuf_iterator<char>(file),{}}).vr>=0)return true;
 }
 return false;
}
static constexpr const char*helperDirectory="/usr/local/libexec/muxless-vr-bridge"; // Holds vrProfile::helperPath.
static bool helperInstalled(const std::string&hash){
 if(hash.empty()||!vrProfile::helperTrusted())return false;
 try{return digest(vrProfile::helperPath)==hash;}catch(const std::exception&){return false;}
}
static void pkexec(std::vector<const char*>args){
 args.insert(args.begin(),"pkexec");args.push_back(nullptr);
 const pid_t child=fork();
 if(!child){execvp("pkexec",const_cast<char*const*>(args.data()));_exit(127);}
 if(child>0)while(waitpid(child,nullptr,0)<0&&errno==EINTR){}
}
// The profile control is root-owned, so an administrator authorizes the helper
// once per helper build. The root step trusts no user-writable path: a fixed
// system shell copies the bytes into a root-owned directory, checks them
// against the verified payload's hash, and only then sets setuid.
static void authorizeProfileHelper(const fs::path&source,const std::string&hash){
 static constexpr const char*script=R"sh(set -eu
d=/usr/local/libexec/muxless-vr-bridge
umask 022
mkdir -p -- "$d"
case $(stat -c %u%A -- "$d") in 0d????-??-?) ;; *) echo "$d must be a root-owned directory only root can write" >&2; exit 1;; esac
t=$(mktemp -- "$d/.muxless-vr-profile.XXXXXX")
trap 'rm -f -- "$t"' EXIT
cat -- "$1" >"$t"
[ "$(sha256sum <"$t")" = "$2  -" ] || { echo "VR profile helper changed before authorization" >&2; exit 1; }
chmod 4755 -- "$t"
mv -f -- "$t" "$d/muxless-vr-profile")sh";
 std::fputs("Authorizing the VR power-profile helper (administrator password requested)...\n",stderr);
 pkexec({"/bin/sh","-c",script,"sh",source.c_str(),hash.c_str()});
}
// Removes the system helper while it is the one this installation authorized.
static std::string removeProfileHelper(const json&record){
 struct stat st{};
 if(lstat(vrProfile::helperPath,&st))return "absent";
 const auto ours=[&](const char*key){return record.is_object()&&record.contains(key)&&helperInstalled(record[key].get<std::string>());};
 if(!ours("sha256")&&!ours("previous_sha256"))return std::string("kept ")+vrProfile::helperPath+": not the helper this installation authorized";
 std::fputs("Removing the VR power-profile helper (administrator password requested)...\n",stderr);
 pkexec({"/bin/sh","-c","rm -f -- \"$1\" && rmdir -- \"${1%/*}\" 2>/dev/null || :","sh",vrProfile::helperPath});
 if(lstat(vrProfile::helperPath,&st))return "removed";
 return std::string("left in place; remove it with: sudo rm ")+vrProfile::helperPath+" && sudo rmdir "+helperDirectory;
}
// The verified payload, read once: the bytes hashed are the bytes installed.
static std::map<std::string,std::string> loadPayload(){
 const auto root=appDir();const auto manifest=readJson(root/"payload.json");
 if(!manifest.contains("files")||!manifest["files"].is_array())throw std::runtime_error("Payload manifest missing; use the AppImage to install");
 std::map<std::string,std::string> payload;
 for(const auto&file:manifest["files"]){
  const auto name=file.value("path",std::string()),path=(root/name).string();auto data=read(path);
  if(name.empty()||!under(path,root)||picosha2::hash256_hex_string(data)!=file.value("sha256",std::string()))throw std::runtime_error("Payload integrity check failed: "+path);
  payload[name]=std::move(data);
 }
 return payload;
}

struct LaunchSlot {size_t start=0,end=0,insert=0;std::string value;bool found=false,app=false;};
static bool vdfKey(std::string value,const char* key){for(auto&c:value)c=std::tolower(static_cast<unsigned char>(c));return value==key;}
static LaunchSlot launchSlot(const std::string&text){
 struct Token{std::string value;size_t start,end;bool brace=false;};std::vector<Token>tokens;size_t p=0;
 while(p<text.size()){
  if(isspace(static_cast<unsigned char>(text[p]))){++p;continue;}
  if(text[p]=='/'&&p+1<text.size()&&text[p+1]=='/'){while(p<text.size()&&text[p]!='\n')++p;continue;}
  size_t start=p;std::string value;bool brace=text[p]=='{'||text[p]=='}';
  if(brace)value=text.substr(p++,1);
  else if(text[p]=='"'){
   ++p;
   while(p<text.size()&&text[p]!='"'){
    if(text[p]=='\\'){
     if(++p==text.size())throw std::runtime_error("Truncated Steam profile escape");
     char c=text[p++];value+=c=='n'?'\n':c=='r'?'\r':c=='t'?'\t':c;
    }else value+=text[p++];
   }
   if(p==text.size())throw std::runtime_error("Unclosed quote in Steam profile; no launch options written");
   ++p;
  }else while(p<text.size()&&!isspace(static_cast<unsigned char>(text[p]))&&text[p]!='{'&&text[p]!='}')value+=text[p++];
  tokens.push_back({value,start,p,brace});
 }
 LaunchSlot result;size_t i=0;
 std::function<void(std::vector<std::string>)>walk=[&](std::vector<std::string>path){
  bool app=path.size()>1&&path.back()=="250820"&&vdfKey(path[path.size()-2],"apps");
  while(i<tokens.size()){
   if(tokens[i].brace){
    if(tokens[i].value!="}"||path.empty())throw std::runtime_error("Unexpected brace in Steam profile");
    if(app){result.app=true;result.insert=tokens[i].start;}
    ++i;return;
   }
   std::string key=tokens[i++].value;
   if(i==tokens.size())throw std::runtime_error("Missing Steam profile value");
   if(tokens[i].brace){
    if(tokens[i].value!="{")throw std::runtime_error("Missing Steam profile value before closing brace");
    ++i;auto child=path;child.push_back(key);walk(child);
   }else{
    if(app&&vdfKey(key,"launchoptions")){result.start=tokens[i].start;result.end=tokens[i].end;result.value=tokens[i].value;result.found=true;}
    ++i;
   }
  }
  if(!path.empty())throw std::runtime_error("Unclosed section in Steam profile; no launch options written");
 };
 walk({});return result;
}

// Every account profile that lists SteamVR, read once. A profile that cannot
// be parsed carries `error`; it is left untouched and reported.
struct SteamProfile {fs::path file;std::string text,error;LaunchSlot slot;};
static std::vector<SteamProfile> steamProfiles(){
 std::vector<SteamProfile>profiles;std::set<fs::path>roots;std::error_code ec;
 // Removal discovers Steam profiles independently of runtime/driver JSON.
 for(auto root:{home()/".local/share/Steam",home()/".steam/root",home()/".steam/steam",xdg("XDG_DATA_HOME",home()/".local/share")/"Steam"})if(fs::exists(root/"steamapps"))roots.insert(fs::weakly_canonical(root));
 for(auto root:roots){auto userdata=root/"userdata";if(!fs::exists(userdata))continue;for(auto&e:fs::directory_iterator(userdata,ec)){
  SteamProfile p{e.path()/"config/localconfig.vdf"};if(!fs::is_regular_file(p.file))continue;p.text=read(p.file);
  try{p.slot=launchSlot(p.text);if(!p.slot.app)continue;}catch(const std::exception&error){p.error=error.what();}
  profiles.push_back(std::move(p));
 }}
 return profiles;
}
static void setLaunch(const SteamProfile&profile,const std::string&value){
 auto text=profile.text;const auto&slot=profile.slot;
 if(slot.found)text.replace(slot.start,slot.end-slot.start,json(value).dump());
 else text.insert(slot.insert,"\t\t\t\t\t\t\"LaunchOptions\"\t\t"+json(value).dump()+"\n\t\t\t\t\t");
 if(launchSlot(text).value!=value)throw std::runtime_error("SteamVR launch option could not be serialized safely");
 write(profile.file,text,&profile.text);
}
static bool managerSkipSteamConfig=false;
// `before` stays the value from before the first install while the option
// still holds exactly what that install wrote, so uninstall can restore it.
static json configureSteam(const std::vector<SteamProfile>&profiles,const json&previous){
 json changes=json::array();
 const auto launcher=(prefix()/"bin/wmr-gpu-bridge").string();const bool running=!processes("steam").empty();
 for(const auto&p:profiles){
  if(!p.error.empty()){changes.push_back({{"file",p.file.string()},{"applied",false},{"note","Left untouched: "+p.error}});continue;}
  const auto&current=p.slot.value;auto before=current;
  for(const auto&c:previous)if(c.value("file","")==p.file.string()&&c.value("applied",false)&&c.value("after","")==current)before=c.value("before",current);
  try{
   auto after=steamLaunch::configure(current,launcher);
   if(!running&&after!=current)setLaunch(p,after);
   changes.push_back({{"file",p.file.string()},{"before",before},{"after",after},{"applied",!running||after==current},{"note",running?"Steam is running; exit Steam and rerun --install to apply":"Existing environment, driver launcher and arguments preserved"}});
  }catch(const std::exception&e){
   changes.push_back({{"file",p.file.string()},{"before",current},{"after",current},{"applied",false},{"note",e.what()}});
  }
 }
 return changes;
}
static void verifySteamLaunch(json&report){
 auto launcher=prefix()/"bin/wmr-gpu-bridge";
 for(const auto&p:steamProfiles()){
  const auto name="SteamVR launch integration ("+p.file.string()+")";
  if(!p.error.empty()){check(report,name,"warn","Cannot parse this Steam profile: "+p.error);continue;}
  try{
   bool valid=steamLaunch::installed(p.slot.value,launcher.string());
   check(report,name,valid?"ok":"warn",valid?"Bridge runs before the existing SteamVR launcher":"Bridge is missing or is an argument to another launcher; fully quit Steam and rerun --install. Suggested: "+steamLaunch::configure(p.slot.value,launcher.string()));
  }catch(const std::exception&e){check(report,name,"warn",e.what());}
 }
}

struct ManagerLock {int fd;ManagerLock(){fs::create_directories(state());fd=open((state()/"manager.lock").c_str(),O_CREAT|O_RDWR|O_CLOEXEC,0600);if(fd<0||flock(fd,LOCK_EX))throw std::runtime_error("Cannot lock installation state");}~ManagerLock(){flock(fd,LOCK_UN);close(fd);}};

// Earlier releases edited these files; both repairs now run in memory as
// patches 7 and 8. These commands report and undo such an edit. Each repair
// finds its bytes from the file's own structure; see its header.
struct SteamVRFileRepair {
 const char *command, *description, *relativePath;
 steamvrFile::Spans (*locate)(std::string_view);
};
static constexpr SteamVRFileRepair roomSetupRepair{
 "--room-setup-fix", "Room Setup assembly",
 "tools/steamvr_room_setup/linux64/steamvr_room_setup_Data/Managed/Assembly-CSharp.dll", steamvrRoomSetup::locate};
static constexpr SteamVRFileRepair pipewireAudioRepair{
 "--pipewire-audio-fix", "PipeWire audio metadata handler", "bin/linux64/vrserver", steamvrPipewire::locate};

// Counts the located spans holding their stock and their repaired bytes.
static std::pair<size_t, size_t> spanStates(const steamvrFile::Spans& spans, std::string_view bytes) {
 size_t stock = 0, repaired = 0;
 for (const auto& span : spans) {
  const auto current = bytes.substr(span.offset, span.stock.size());
  stock += current == span.stock;
  repaired += current == span.repaired;
 }
 return {stock, repaired};
}

static json repairSteamVRFile(const SteamVRFileRepair& repair, const std::string& action) {
 const bool restore = action == "restore";
 if (!restore && action != "status")
  throw std::runtime_error(std::string("Usage: ") + repair.command + " [status | restore]; the repair itself is a SteamVR patch (--toggle-patches)");
 const auto runtime = discover().steamvr;
 if (runtime.empty()) throw std::runtime_error("SteamVR installation not found");
 const auto path = runtime / repair.relativePath;
 std::optional<ManagerLock> lock;
 if (restore) {
  lock.emplace();
  for (const char* name : {"vrstartup", "vrmonitor", "vrserver", "vrcompositor", "vrroomsetup", "steamvr_room_setup"})
   if (!processes(name).empty()) throw std::runtime_error("Close Room Setup and SteamVR before restoring this file");
 }
 if (!fs::is_regular_file(fs::symlink_status(path)))
  throw std::runtime_error(std::string("Missing or unsupported ") + repair.description + ": " + path.string());
 const auto before = read(path);
 const auto spans = repair.locate(before);
 const auto [stock, repaired] = spanStates(spans, before);
 // Recognized: every span holds either its stock or its repaired bytes.
 const bool known = !spans.empty() && stock + repaired == spans.size();
 json result{{"path", path.string()},
             {"state", !known ? "unrecognized" : !repaired ? "stock" : !stock ? "edited by an earlier release" : "partly edited by an earlier release"},
             {"sha256", picosha2::hash256_hex_string(before)}};
 if (!restore || (known && !repaired)) return result;
 if (!known) throw std::runtime_error(std::string("Unrecognized ") + repair.description + " left unchanged: " + path.string());
 auto after = before;
 for (const auto& span : spans) after.replace(span.offset, span.stock.size(), span.stock);
 const auto restored = repair.locate(after);
 if (restored.empty() || spanStates(restored, after).first != restored.size())
  throw std::runtime_error("Restored SteamVR file did not match the stock instructions or metadata");
 write(path, after, &before);
 result["state"] = "stock";
 result["changed"] = true;
 result["sha256"] = picosha2::hash256_hex_string(after);
 return result;
}


static bool managedDriverEntry(const json&entry,const fs::path&managedPrefix){
 return entry.is_string()&&fs::path(entry.get<std::string>()).filename()==vrserverDriverName&&
        under(entry.get<std::string>(),managedPrefix/"lib/wmr-gpu-bridge");
}
// Replaces every package-owned driver entry with `directory` (empty: unregister); other drivers stay.
static json registerVrserverDriver(OpenVrPaths openvr,const fs::path&directory,const fs::path&managedPrefix){
 json result={{"path",openvr.file.string()},{"registered",false}};
 if(!openvr.present)return result;
 if(!openvr.error.empty()){result["note"]=openvr.error+"; left untouched";return result;}
 auto&drivers=openvr.value["external_drivers"];
 json kept=json::array();
 if(drivers.is_array())for(const auto&entry:drivers)if(!managedDriverEntry(entry,managedPrefix))kept.push_back(entry);
 if(!directory.empty())kept.push_back(directory.string());
 if(kept!=drivers&&!(drivers.is_null()&&kept.empty())){drivers=kept;write(openvr.file,openvr.value.dump(1,'\t')+"\n",&openvr.text);}
 result["registered"]=!directory.empty();return result;
}
static bool vrserverDriverRegistered(const fs::path&directory){
 const auto drivers=readOpenVr().value.value("external_drivers",json::array());
 return std::find(drivers.begin(),drivers.end(),json(directory.string()))!=drivers.end();
}
// Removes `directory` and its parents while they are empty, stopping at `stop`.
static void removeEmptyParents(fs::path directory,const fs::path&stop){
 std::error_code ec;
 while(directory!=stop&&directory.has_relative_path()&&fs::remove(directory,ec))directory=directory.parent_path();
}
static fs::path steamDesktop(){return xdg("XDG_DATA_HOME",prefix()/"share")/"applications/wmr-gpu-bridge-steam.desktop";}
// The legacy standalone adapter has its own receipt. Migrate only its exact,
 // receipt-owned files and keep the bridge's removal protocol unchanged.
static std::vector<fs::path> legacyShaderFiles(){
 auto dir=home()/".local/lib/wmr-steamvr-compat";
 auto receipt=dir/"receipt.json";
 auto manifest=xdg("XDG_DATA_HOME",home()/".local/share")/"vulkan/implicit_layer.d/wmr_steamvr_shader_compat.json";
 auto library=dir/"libwmr-steamvr-compat.so";
 auto present=[](const fs::path& path){return fs::symlink_status(path).type()!=fs::file_type::not_found;};
 if(!present(manifest))return {};
 auto reject=[](){throw std::runtime_error("Standalone shader adapter files are untracked or modified; resolve them before installing");};
 if(!under(dir,home()/".local/lib")||fs::is_symlink(fs::symlink_status(dir))||!fs::is_regular_file(fs::symlink_status(receipt)))reject();
 auto owned=readJson(receipt);
 if(!owned.is_object()||!owned.contains("manifest")||!owned.contains("library"))reject();
 for(const auto& item:{std::make_pair(manifest,"manifest"),std::make_pair(library,"library")}){
  if(!present(item.first))continue;
  if(!fs::is_regular_file(fs::symlink_status(item.first)))reject();
  auto hash=digest(item.first);
  if(hash!=owned.value(item.second,"")&&hash!=owned.value(std::string("previous_")+item.second,""))reject();
 }
 return {library,manifest,receipt};
}
static bool ownedFile(const fs::path& p,fs::file_status status,const json& f){
  bool owned=false;
  if(fs::is_symlink(status)){
   if(f.value("kind","")=="desktop-symlink"){
    auto target=fs::read_symlink(p);bool current=target==fs::path(f["target"].get<std::string>());bool previous=f.contains("previous_target")&&target==fs::path(f["previous_target"].get<std::string>());
    if(current||previous)owned=!fs::exists(p)||digest(p)==f[current?"sha256":"previous_sha256"].get<std::string>();
   }
  }else if(fs::is_regular_file(status)){auto hash=digest(p);owned=hash==f["sha256"].get<std::string>()||hash==f.value("previous_sha256","");}
 return owned;
}
struct Patch {const char*id;const char*name;const char*file;const char*purpose;};
static const Patch patches[]={
 {"001","Descriptor cache ownership","descriptor-arena.enabled","Prevents descriptor-pool exhaustion; owns, frees and reclaims backing allocations."},
 {"002","Shader/layout compatibility","shader-compat.enabled","Repairs the recognized incompatible SteamVR shader and layout when present."},
 {"006","Upload staging retirement","transfer-ring.enabled","Retires completed uploads safely, preventing staging-buffer exhaustion and related compositor crashes."},
 {"009","Shared resource release","shared-resource-release.enabled","Guards recognized SteamVR shared-resource cleanup against stale virtual dispatch."},
 {"010","Camera status reply","camera-status.enabled","Prevents the vrserver crash when recentering, Room View or Room Setup query an inactive headset camera."},
 {"011","VR overlay texture release","overlay-texture-release.enabled","Prevents the Steam web helper crash (Steam restarting its window) after a game exits in VR."},
 {"003A","Room Setup exit","room-setup-exit.enabled","Lets Room Setup shut down normally after saving calibration instead of killing its own process."},
 {"012","PipeWire audio metadata","pipewire-audio.enabled","Prevents the vrserver crash when the default audio output is cleared."},
 {"013","Input high-water mark","input-high-water-mark.enabled","Prevents constant game stutter after the headset wakes from standby."}
};
static fs::path patchDirectory(){return prefix()/"lib/wmr-gpu-bridge/patches";}
static bool patchOn(const Patch&p){auto text=read(patchDirectory()/p.file);return text=="1\n"||text=="1";}
static void patchHelp(){
 const char*rule="------------------------------------------------------------------------";
 std::cout<<rule<<"\nSteamVR patches (independent of the display bridge)\n"<<rule<<"\n\n"
          <<"Usage: --toggle-patches [help | all | 1 | 2 | 3 | 4 | 5 | 6 | 7 | 8 | 9]\n\n"
          <<"Restart SteamVR to apply changes.\n\n";
 for(size_t i=0;i<sizeof(patches)/sizeof(patches[0]);++i){
  const auto&p=patches[i];
  std::cout<<" "<<i+1<<": "<<p.name<<" ["<<(patchOn(p)?"selected":"not selected")<<"]\n"
           <<"   -"<<p.purpose<<"\n\n";
 }
 std::cout<<"Disabling a required repair can reintroduce crashes. No SteamVR files are edited.\n\n"
          <<" all\n   -toggle between enabling and disabling every patch.\n";
}
// Removal protocol 1: schema-1 receipts remain readable by legacy AppImages.
// New metadata is additive; paths and receipt order are part of the ABI.
static bool lexicallyUnder(const fs::path&p,const fs::path&root){
 if(!p.is_absolute()||p!=p.lexically_normal())return false;
 auto relative=p.lexically_relative(root.lexically_normal());
 return !relative.empty()&&relative!="."&&*relative.begin()!="..";
}
static bool isHash(const json&h){return h.is_string()&&h.get<std::string>().size()==64&&h.get<std::string>().find_first_not_of("0123456789abcdef")==std::string::npos;}
static void validateRemoval(const json&receipt,const fs::path&managedPrefix){
 if(!managedPrefix.is_absolute()||managedPrefix!=managedPrefix.lexically_normal()||managedPrefix==managedPrefix.root_path())throw std::runtime_error("Invalid install prefix in receipt");
 if(!receipt.contains("files")||!receipt["files"].is_array()||receipt.value("schema",1)!=1)throw std::runtime_error("Unsupported or malformed removal receipt");
 auto data=xdg("XDG_DATA_HOME",managedPrefix/"share");
 auto manifest=data/"vulkan/implicit_layer.d/wmr_gpu_bridge.json";
 auto desktop=data/"applications/wmr-gpu-bridge-steam.desktop";
 auto lib=managedPrefix/"lib/wmr-gpu-bridge";
 for(const auto&f:receipt["files"]){
  if(!f.is_object()||!f.contains("path")||!f["path"].is_string()||!f.contains("sha256")||!f["sha256"].is_string())throw std::runtime_error("Malformed owned file in receipt");
  fs::path p=f["path"].get<std::string>();
  if(!isHash(f["sha256"]))throw std::runtime_error("Invalid owned checksum in receipt");
  if(f.contains("previous_sha256")&&!isHash(f["previous_sha256"]))throw std::runtime_error("Invalid previous checksum");
  bool payload=lexicallyUnder(p,lib)&&under(p.parent_path(),lib);
  bool fixed=p==managedPrefix/"bin/wmr-gpu-bridge"||p==manifest||p==desktop;
  if(!payload&&!fixed)throw std::runtime_error("Receipt contains an out-of-scope path");
  if(f.contains("previous_target")&&(!f["previous_target"].is_string()||!lexicallyUnder(fs::path(f["previous_target"].get<std::string>()),lib)))throw std::runtime_error("Invalid previous desktop alias");
  if(f.value("kind","")=="desktop-symlink"){
   if(p!=desktop||!f.contains("target")||!f["target"].is_string()||!lexicallyUnder(fs::path(f["target"].get<std::string>()),lib))throw std::runtime_error("Invalid desktop alias in receipt");
  }
 }
 if(receipt.value("manifest",manifest.string())!=manifest.string())throw std::runtime_error("Receipt manifest does not match managed registration");
 const auto launch=receipt.value("launch_options",json::array());
 if(!launch.is_array())throw std::runtime_error("Malformed launch options in receipt");
 for(const auto&c:launch)if(!c.is_object()||!c.value("file",json()).is_string()||!c.value("before",json("")).is_string()||!c.value("after",json("")).is_string()||!c.value("applied",json(false)).is_boolean())
  throw std::runtime_error("Malformed launch options in receipt");
 if(receipt.contains("vr_profile_helper")){
  const auto&h=receipt["vr_profile_helper"];
  if(!h.is_object()||!isHash(h.value("sha256",json()))||(h.contains("previous_sha256")&&!isHash(h["previous_sha256"])))throw std::runtime_error("Malformed VR profile helper record in receipt");
 }
}
// The validated receipt's prefix. Only that prefix can update or remove it.
static fs::path receiptPrefix(const json&receipt){
 const auto recorded=receipt.is_object()?receipt.value("prefix",json(prefix().string())):json();
 if(!recorded.is_string())throw std::runtime_error("Invalid install prefix in receipt");
 validateRemoval(receipt,recorded.get<std::string>());return recorded.get<std::string>();
}
// Another prefix or data directory would carry the old paths over and make the
// receipt unremovable, so changing either requires removal with the old ones.
static void requireSameInstallation(const json&receipt){
 const auto field=[&](const char*key,const std::string&current){const auto v=receipt.is_object()?receipt.value(key,json(current)):json();return v.is_string()?v.get<std::string>():std::string("(invalid)");};
 const auto installed=field("prefix",prefix().string()),manifest=field("manifest",manifestPath().string());
 if(installed!=prefix().string()||manifest!=manifestPath().string())
  throw std::runtime_error("Installed with prefix "+installed+" and Vulkan manifest "+manifest+"; run --uninstall with that WMR_BRIDGE_PREFIX and XDG_DATA_HOME first");
 validateRemoval(receipt,prefix());
}
static json togglePatches(std::string target){
 if(target.rfind("SVR-",0)==0)target.erase(0,4);
 if(target=="1")target="001";else if(target=="2")target="002";else if(target=="3")target="006";else if(target=="4")target="009";else if(target=="5")target="010";else if(target=="6")target="011";else if(target=="7")target="003A";else if(target=="8")target="012";else if(target=="9")target="013";
 if(target!="all"&&std::none_of(std::begin(patches),std::end(patches),[&](const Patch&p){return target==p.id;}))throw std::runtime_error("Unknown patch ID; use --toggle-patches help");
 ManagerLock lock;auto receiptFile=state()/"install-receipt.json";auto receipt=readJson(receiptFile);
 if(!fs::exists(receiptFile))throw std::runtime_error("Install the AppImage before changing patches");
 requireSameInstallation(receipt);
 bool allOn=std::all_of(std::begin(patches),std::end(patches),[](const Patch&p){return patchOn(p);});
 json changes=json::array();
 for(const auto&p:patches)if(target=="all"||target==p.id){
  auto path=patchDirectory()/p.file;auto found=std::find_if(receipt["files"].begin(),receipt["files"].end(),[&](const json&f){return f.value("path","")==path.string();});
  if(found==receipt["files"].end()||!fs::is_regular_file(fs::symlink_status(path))||!ownedFile(path,fs::symlink_status(path),*found))throw std::runtime_error("Patch setting is missing, modified or not owned: "+path.string());
 }
 for(const auto&p:patches)if(target=="all"||target==p.id){
  auto path=patchDirectory()/p.file;bool enabled=target=="all"?!allOn:!patchOn(p);std::string text=enabled?"1\n":"0\n";
  auto found=std::find_if(receipt["files"].begin(),receipt["files"].end(),[&](const json&f){return f.value("path","")==path.string();});
  (*found)["previous_sha256"]=(*found)["sha256"];(*found)["sha256"]=picosha2::hash256_hex_string(text);
  write(receiptFile,receipt.dump(2)+"\n");write(path,text);found->erase("previous_sha256");
  write(receiptFile,receipt.dump(2)+"\n");changes.push_back({{"id",p.id},{"name",p.name},{"selected",enabled}});
 }
 return {{"patches",changes},{"restart_required",true},{"note","Changes take effect on the next SteamVR launch; patch-specific compatibility checks remain enforced."}};
}
static json applySteamVRTuning(){
 ManagerLock lock;
 if(!processes("steam").empty()||!processes("vrserver").empty()||
    !processes("vrcompositor").empty()||!processes("vrmonitor").empty())
  throw std::runtime_error("Fully quit Steam and SteamVR before changing SteamVR settings");
 const auto roots=discover().steamRoots;
 if(roots.size()!=1)throw std::runtime_error("Expected one native Steam installation");
 const auto path=*roots.begin()/"config/steamvr.vrsettings";
 auto settings=fs::exists(path)?json::parse(read(path)):json::object();
 if(!settings.is_object()||(settings.contains("steamvr")&&!settings["steamvr"].is_object()))
  throw std::runtime_error("Invalid steamvr.vrsettings structure");
 const auto before=settings;
 auto& steamvr=settings["steamvr"];
 steamvr["forceDisableLinuxVulkanAsync"]=true;
 steamvr["inHMDRoomSetupDebug"]=true;
 if(settings!=before)write(path,settings.dump(3)+"\n");
 return {{"path",path.string()},{"changed",settings!=before},
         {"forceDisableLinuxVulkanAsync",true},{"inHMDRoomSetupDebug",true}};
}

static json install(){const auto payload=loadPayload();ManagerLock lock;auto preflight=doctor();for(const auto&c:preflight["checks"])if(c["level"]=="error")throw std::runtime_error("Preflight: "+c["name"].get<std::string>()+": "+c["detail"].get<std::string>()+"; run --doctor for the full report");if(!processes("vrcompositor").empty()||!processes("vrserver").empty())throw std::runtime_error("Close SteamVR before installing/upgrading");
 // Every input is read and validated before the first write.
 legacyShaderFiles();
 const auto libdir=libraryDirectory(),receiptFile=state()/"install-receipt.json";json receipt=readJson(receiptFile);
 if(fs::exists(receiptFile))requireSameInstallation(receipt);else receipt={{"files",json::array()}};
 std::map<std::string,json>files;for(auto&f:receipt["files"])files[f["path"].get<std::string>()]=f;
 auto existing=readJson(manifestPath());
 if(fs::exists(manifestPath())){
  json layers=existing.contains("layers")?existing["layers"]:json::array();
  if(existing.contains("layer"))layers.push_back(existing["layer"]);
  if(!layers.is_array()||layers.empty())throw std::runtime_error("Existing manifest is malformed; refusing overwrite");
  for(const auto&layer:layers){
   auto name=layer.value("name","");
   if(name!="VK_LAYER_WMR_gpu_bridge"&&name!="VK_LAYER_MUXLESS_bridge"&&name!="VK_LAYER_MUXLESS_steamvr_patches")throw std::runtime_error("Manifest is owned by another layer");
   fs::path previous=layer.value("library_path","");
   if(!under(previous,prefix()/"lib/wmr-gpu-bridge"))throw std::runtime_error("Existing layer points outside the managed prefix");
   if(fs::is_regular_file(previous))files[previous.string()]={{"path",previous.string()},{"sha256",digest(previous)}};
  }
 }
 for(const auto&p:patches){
  auto path=patchDirectory()/p.file;auto previous=files.find(path.string());
  auto status=fs::symlink_status(path);
  if(status.type()!=fs::file_type::not_found&&
     (previous==files.end()||!ownedFile(path,status,previous->second)))
   throw std::runtime_error("Patch setting is not owned or was modified: "+path.string());
 }
 std::vector<std::pair<const std::string*,fs::path>>copies;
 for(const auto&[source,destination]:std::initializer_list<std::pair<const char*,fs::path>>{
  {"usr/lib/libmuxless_vr_bridge.so",libdir/"libmuxless_vr_bridge.so"},{"usr/lib/libsteamvr_runtime_patches.so",libdir/"libsteamvr_runtime_patches.so"},
  {"usr/bin/wmr-gpu-bridge",prefix()/"bin/wmr-gpu-bridge"},{"usr/bin/muxless-vr-bridge-manager",libdir/"muxless-vr-bridge-manager"},
  {"usr/bin/muxless-vr-bridge-probe",libdir/"muxless-vr-bridge-probe"},{"usr/bin/muxless-vr-profile",libdir/"muxless-vr-profile"},
  {"usr/lib/steamvr-driver/driver.vrdrivermanifest",vrserverDriverDirectory(libdir)/"driver.vrdrivermanifest"},
  {"usr/lib/steamvr-driver/driver_muxless_steamvr_patches.so",vrserverDriverDirectory(libdir)/"bin/linux64/driver_muxless_steamvr_patches.so"}}){
  const auto found=payload.find(source);
  if(found==payload.end())throw std::runtime_error(std::string("Payload lacks ")+source);
  copies.push_back({&found->second,destination});
 }
 const auto helperHash=picosha2::hash256_hex_string(payload.at("usr/bin/muxless-vr-profile"));
 const auto previousHelper=receipt.value("vr_profile_helper",json::object()).value("sha256","");
 const auto profiles=managerSkipSteamConfig?std::vector<SteamProfile>{}:steamProfiles();
 const auto openvr=readOpenVr();
 // Writes begin here.
 auto desktop=steamDesktop();
 auto oldShortcut=files.find(desktop.string());
 if(oldShortcut!=files.end()){
  auto status=fs::symlink_status(desktop);
  if(status.type()==fs::file_type::not_found)files.erase(oldShortcut);
  else if(ownedFile(desktop,status,oldShortcut->second)){
   fs::remove(desktop);
   files.erase(oldShortcut);
  }
 }
 // The root-owned helper lives outside the prefix, recorded as additive receipt metadata.
 json helper=helperInstalled(previousHelper)?json{{"path",vrProfile::helperPath},{"sha256",previousHelper}}:json();
 // Write-ahead ownership: an interrupted copy/upgrade remains removable.
 auto persistReceipt=[&](){
  json current={{"schema",1},{"removal_protocol",1},{"version",MUXLESS_VR_BRIDGE_VERSION},{"prefix",prefix().string()},{"manifest",manifestPath().string()},{"files",json::array()}};
  if(!helper.is_null())current["vr_profile_helper"]=helper;
  if(files.count(desktop.string()))current["files"].push_back(files.at(desktop.string()));
  for(auto&f:files)if(f.first!=desktop.string())current["files"].push_back(f.second);
  write(receiptFile,current.dump(2)+"\n");
 };
 auto record=[&](const fs::path&path,const std::string&hash){
  json owned={{"path",path.string()},{"sha256",hash}};auto old=files.find(path.string());
  if(old!=files.end()&&old->second.value("sha256","")!=hash)owned["previous_sha256"]=old->second["sha256"];
  files[path.string()]=owned;persistReceipt();
 };
 // The user copy of the helper is an ordinary payload file: the source the
 // root step checks, never setuid itself.
 for(const auto&[data,destination]:copies){record(destination,picosha2::hash256_hex_string(*data));write(destination,*data,nullptr,0755);}
 const bool advertised=vrProfileAdvertised();
 if(advertised&&!helperInstalled(helperHash)){
  helper={{"path",vrProfile::helperPath},{"sha256",helperHash}};if(!previousHelper.empty()&&previousHelper!=helperHash)helper["previous_sha256"]=previousHelper;
  persistReceipt();authorizeProfileHelper(libdir/"muxless-vr-profile",helperHash);
 }
 const bool helperReady=helperInstalled(helperHash);
 if(helperReady)helper={{"path",vrProfile::helperPath},{"sha256",helperHash}};
 else if(!helperInstalled(previousHelper))helper=json();
 else helper={{"path",vrProfile::helperPath},{"sha256",previousHelper}};
 auto manifest=managedManifest(libdir);
 for(const auto&p:patches){
  auto path=patchDirectory()/p.file;
  if(!fs::exists(path)){std::string text="1\n";record(path,picosha2::hash256_hex_string(text));write(path,text);}
 }
 // Diagnostic observer is never activated by release toggles.
 auto observer=patchDirectory()/"descriptor-observer.enabled";std::string observerText="0\n";
 record(observer,picosha2::hash256_hex_string(observerText));write(observer,observerText);
 auto manifestText=manifest.dump(2)+"\n";record(manifestPath(),picosha2::hash256_hex_string(manifestText));write(manifestPath(),manifestText);
 const auto previousLaunch=receipt.value("launch_options",json::array());
 auto launchChanges=managerSkipSteamConfig?previousLaunch:configureSteam(profiles,previousLaunch);
 auto driverRegistration=registerVrserverDriver(openvr,vrserverDriverDirectory(libdir),prefix());
 for(auto it=files.begin();it!=files.end();){
  fs::path path=it->first;
  if(under(path,prefix()/"lib/wmr-gpu-bridge")&&!under(path,libdir)&&!under(path,patchDirectory())){
   auto status=fs::symlink_status(path);
   if(status.type()==fs::file_type::not_found||ownedFile(path,status,it->second)){
    if(status.type()!=fs::file_type::not_found)fs::remove(path);
    removeEmptyParents(path.parent_path(),prefix()/"lib/wmr-gpu-bridge");it=files.erase(it);continue;
   }
  }
  ++it;
 }
 for(auto&f:files){f.second.erase("previous_sha256");f.second.erase("previous_target");}receipt={{"launch_options",launchChanges},{"steamvr_driver",driverRegistration},{"schema",1},{"version",MUXLESS_VR_BRIDGE_VERSION},{"prefix",prefix().string()},{"manifest",manifestPath().string()},{"files",json::array()}};// Compatibility ABI: unlink desktop alias before removing its payload.
 receipt["removal_protocol"]=1;
 if(!helper.is_null())receipt["vr_profile_helper"]=helper;
 if(files.count(desktop.string()))receipt["files"].push_back(files.at(desktop.string()));
 for(auto&f:files)if(f.first!=desktop.string())receipt["files"].push_back(f.second);
 write(receiptFile,receipt.dump(2)+"\n");
 for(const auto& path:legacyShaderFiles())fs::remove(path);
 return {{"installed",true},{"version",MUXLESS_VR_BRIDGE_VERSION},{"launch_option","\""+(prefix()/"bin/wmr-gpu-bridge").string()+"\" %command%"},{"launch_options",launchChanges},{"steamvr_driver",driverRegistration},
         {"vr_profile_helper",helperReady?"authorized":advertised?"not authorized":"not needed; no GPU advertises a VR power profile"},
         {"note",processes("steam").empty()?"per-user activation installed; review launch_options for changes or manual configuration notes":"per-user activation installed; Steam is running so launch options were not edited. Fully quit Steam and rerun --install to preserve and wrap its existing driver launcher"}};
}
static json verify(){json report={{"checks",json::array()},{"runtime",runtimeStatus()}};auto receipt=readJson(state()/"install-receipt.json");if(!receipt.contains("files")){check(report,"installation receipt","error","missing; install using AppImage");return report;}
 try{receiptPrefix(receipt);}catch(const std::exception&e){check(report,"installation receipt","error",e.what());return report;}
 for(auto&f:receipt["files"]){fs::path path=f["path"].get<std::string>();bool ok=fs::is_regular_file(path)&&digest(path)==f["sha256"].get<std::string>();check(report,path.string(),ok?"ok":"error",ok?"checksum matches":"missing or changed");}auto manifest=readJson(manifestPath());json layers=manifest.value("layers",json::array());if(manifest.contains("layer"))layers.push_back(manifest["layer"]);
 const bool correctRegistration=manifest==managedManifest(libraryDirectory());
 check(report,"Vulkan registration",correctRegistration?"ok":"error",correctRegistration?
       "Bridge activation and repair layer order match the package":"Managed layer registration differs from this package; rerun --install");
 for(const auto&layer:layers){auto library=layer.value("library_path","");void*handle=dlopen(library.c_str(),RTLD_NOW|RTLD_LOCAL);bool ok=handle&&dlsym(handle,"vkNegotiateLoaderLayerInterfaceVersion");check(report,layer.value("name","layer"),ok?"ok":"error",ok?"library dependencies resolve and loader entry point exists":(handle?"entry point missing":dlerror()));if(handle)dlclose(handle);}
 const bool authorized=helperInstalled(receipt.value("vr_profile_helper",json::object()).value("sha256","")),advertised=vrProfileAdvertised();
 check(report,"VR workload profile helper",authorized||!advertised?"ok":"warn",authorized?std::string("Authorized at ")+vrProfile::helperPath:
       !advertised?"No GPU advertises a VR power profile; not needed":"Not authorized; rerun --install and approve the administrator prompt");
 const auto driver=vrserverDriverDirectory(libraryDirectory());
 const auto driverLibrary=driver/"bin/linux64/driver_muxless_steamvr_patches.so";
 const bool registered=vrserverDriverRegistered(driver);
 check(report,"SteamVR server repair driver registration",registered?"ok":"warn",registered?
       "Registered for vrserver repairs ("+driver.string()+")":"Not registered in "+readOpenVr().file.string()+"; vrserver repairs (SVR-010) are inactive. Quit SteamVR and rerun --install");
 {void*handle=dlopen(driverLibrary.c_str(),RTLD_NOW|RTLD_LOCAL);bool ok=handle&&dlsym(handle,"HmdDriverFactory");
  check(report,"SteamVR server repair driver",ok?"ok":"error",ok?"library dependencies resolve and driver entry point exists":(handle?"entry point missing":dlerror()));if(handle)dlclose(handle);}
 verifySteamLaunch(report);return report;}
static json uninstall(){
 ManagerLock lock;
 if(!processes("vrcompositor").empty()||!processes("vrserver").empty())throw std::runtime_error("Close SteamVR before uninstalling");
 auto receiptFile=state()/"install-receipt.json";
 if(!fs::exists(receiptFile)){
  if(fs::symlink_status(manifestPath()).type()!=fs::file_type::not_found||fs::symlink_status(prefix()/"bin/wmr-gpu-bridge").type()!=fs::file_type::not_found)throw std::runtime_error("No install receipt; refusing untracked removal");
  return {{"removed",json::array()},{"preserved_modified_files",json::array()},{"already_uninstalled",true}};
 }
 const auto receipt=readJson(receiptFile);const auto managedPrefix=receiptPrefix(receipt);
 const auto launcher=(managedPrefix/"bin/wmr-gpu-bridge").string();
 // Every edit is planned before the first write. Never run an executable named
 // by a receipt; no GPU probe, payload or Oasis is needed for removal. A
 // foreign file that cannot be parsed is left untouched, unless it still
 // starts what this removal deletes.
 std::vector<std::pair<const SteamProfile*,std::string>>launchEdits;json untouched=json::array();
 const auto profiles=steamProfiles();
 for(const auto&p:profiles){
  if(!p.error.empty()){
   if(p.text.find(launcher)!=std::string::npos)throw std::runtime_error("Cannot parse "+p.file.string()+" ("+p.error+"), and it still starts the bridge; remove the bridge from SteamVR's launch options in Steam, then retry");
   untouched.push_back(p.file.string()+": "+p.error);continue;
  }
  // The option from before installation returns while it still holds exactly
  // what install wrote; otherwise only the bridge's own token is removed.
  auto value=p.slot.value;
  for(const auto&c:receipt.value("launch_options",json::array()))if(c.value("file","")==p.file.string()&&c.value("applied",false)&&c.value("after","")==value)value=c.value("before",value);
  try{value=steamLaunch::remove(value,launcher);}catch(const std::exception&e){
   if(value.find(launcher)!=std::string::npos)throw std::runtime_error(p.file.string()+": "+e.what()+"; remove the bridge from SteamVR's launch options in Steam, then retry");
  }
  if(value!=p.slot.value)launchEdits.push_back({&p,value});
 }
 if(!launchEdits.empty()&&!processes("steam").empty())throw std::runtime_error("Close Steam to safely remove its shim launch option, then retry uninstall");
 const auto openvr=readOpenVr();
 if(!openvr.error.empty()&&openvr.text.find(vrserverDriverName)!=std::string::npos)throw std::runtime_error(openvr.error+", and it still lists the bridge's SteamVR driver; repair it, then retry");
 for(const auto&[profile,value]:launchEdits)setLaunch(*profile,value);
 auto driverRegistration=registerVrserverDriver(openvr,{},managedPrefix);
 json kept=json::array(),removed=json::array();
 for(auto&f:receipt["files"]){
  fs::path p=f["path"].get<std::string>();auto status=fs::symlink_status(p);if(status.type()==fs::file_type::not_found)continue;
  if(ownedFile(p,status,f)){fs::remove(p);removed.push_back(p.string());if(lexicallyUnder(p,managedPrefix/"lib/wmr-gpu-bridge"))removeEmptyParents(p.parent_path(),managedPrefix/"lib/wmr-gpu-bridge");}
  else kept.push_back(p.string());
 }
 const auto helper=removeProfileHelper(receipt.value("vr_profile_helper",json()));
 // Earlier releases wrote an `enabled` flag that nothing read.
 const auto settings=config()/"settings.conf";const auto flag=read(settings);
 if(flag=="enabled=0\n"||flag=="enabled=1\n"){fs::remove(settings);removeEmptyParents(config(),config().parent_path());}
 if(kept.empty())fs::remove(receiptFile);
 return {{"removed",removed},{"preserved_modified_files",kept},{"untouched_steam_profiles",untouched},{"steamvr_driver",driverRegistration},{"vr_profile_helper",helper},{"logs_preserved",(state()/"runs").string()},{"removal_protocol",1},{"note","Launch integration removed; modified files and logs preserved. Other Steam arguments, drivers, calibration, udev and Bluetooth untouched."}};
}
static void print(const json&r,bool machine){if(machine){std::cout<<r.dump(2)<<"\n";return;}if(r.contains("checks"))for(auto&c:r["checks"])std::cout<<"["<<c["level"].get<std::string>()<<"] "<<c["name"].get<std::string>()<<": "<<c["detail"].get<std::string>()<<"\n";if(r.contains("paths"))std::cout<<"Paths:\n"<<r["paths"].dump(2)<<"\n";if(r.contains("runtime"))std::cout<<"Runtime:\n"<<r["runtime"].dump(2)<<"\n";if(!r.contains("checks"))std::cout<<r.dump(2)<<"\n";}
static void logs(bool follow){fs::path selected;uintmax_t offset=0;for(;;){auto list=runs();fs::path latest;if(!list.empty()){fs::file_time_type time=fs::file_time_type::min();for(auto&e:fs::directory_iterator(list[0]))if(e.path().extension()==".log"&&fs::last_write_time(e.path())>time){latest=e.path();time=fs::last_write_time(e.path());}}if(!latest.empty()){if(latest!=selected){selected=latest;offset=0;std::cout<<"--- "<<selected<<" ---\n";}auto size=fs::file_size(selected);if(size<offset)offset=0;std::ifstream f(selected);f.seekg(offset);std::string chunk(std::istreambuf_iterator<char>(f),{});std::cout<<chunk<<std::flush;offset=size;}else if(!follow){std::cout<<"No managed SteamVR runs yet.\n";}if(!follow)break;std::this_thread::sleep_for(std::chrono::milliseconds(250));}}
int main(int argc,char**argv){try{
 bool machine=false,follow=false,requireRuntime=false;std::string operation="--doctor",target="help";bool chosen=false;
 for(int i=1;i<argc;i++){
  std::string arg=argv[i];
  if(arg=="--json")machine=true;else if(arg=="--follow")follow=true;else if(arg=="--runtime")requireRuntime=true;
  else if(arg=="--no-steam-config")managerSkipSteamConfig=true;
  else {
   if(chosen)throw std::runtime_error("Supply one command; use --help");
   chosen=true;operation=arg;
   if(arg=="--toggle-patches"||arg=="-toggle-patches"){
    operation="--toggle-patches";
    if(i+1<argc&&argv[i+1][0]!='-')target=argv[++i];
   }else if(arg==roomSetupRepair.command||arg==pipewireAudioRepair.command){
    target="status";
    if(i+1<argc&&argv[i+1][0]!='-')target=argv[++i];
   }
  }
 }
 if(operation=="--version"){std::cout<<MUXLESS_VR_BRIDGE_VERSION<<"\n";return 0;}
 if(operation=="--help"){std::cout<<"Muxless VR Bridge " MUXLESS_VR_BRIDGE_VERSION "\nCommands: --install, --uninstall, --doctor [--json], --verify [--runtime], --logs [--follow]\n          --toggle-patches [help | all | 1 | 2 | 3 | 4 | 5 | 6 | 7 | 8 | 9]\n          --steamvr-tuning\n          --room-setup-fix [status | restore]\n          --pipewire-audio-fix [status | restore]\nThe AppImage bundles the independent SteamVR patchset.\n";return 0;}
 if(operation=="--toggle-patches"){
  if(target=="help"){patchHelp();return 0;}print(togglePatches(target),machine);return 0;
 }
 if(operation==roomSetupRepair.command){print(repairSteamVRFile(roomSetupRepair,target),machine);return 0;}
 if(operation==pipewireAudioRepair.command){print(repairSteamVRFile(pipewireAudioRepair,target),machine);return 0;}
 if(operation=="--steamvr-tuning"){print(applySteamVRTuning(),machine);return 0;}
 if(operation=="--doctor"){auto r=doctor();print(r,machine);return std::any_of(r["checks"].begin(),r["checks"].end(),[](const json&c){return c["level"]=="error";})?1:0;}
 if(operation=="--install"){auto r=install();r["verification"]=verify();print(r,machine);return std::any_of(r["verification"]["checks"].begin(),r["verification"]["checks"].end(),[](const json&c){return c["level"]=="error";})?1:0;}
 if(operation=="--verify"){auto r=verify();print(r,machine);if(std::any_of(r["checks"].begin(),r["checks"].end(),[](const json&c){return c["level"]=="error";}))return 1;return requireRuntime&&r["runtime"].value("state","")!="loaded"?2:0;}
 if(operation=="--uninstall"){print(uninstall(),machine);return 0;}
 if(operation=="--logs"){logs(follow);return 0;}
 throw std::runtime_error("Unknown command; use --help");
}catch(const std::exception&e){std::cerr<<"Muxless VR Bridge: "<<e.what()<<"\n";return 1;}}
