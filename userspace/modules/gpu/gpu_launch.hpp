#pragma once
#include <vulkan/vulkan_core.h>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>
#include <map>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <stdexcept>
#include <sys/stat.h>
#include <unistd.h>
#include "../subprocess.hpp"
#include "gpu_inventory.hpp"
#include "../../third_party/nlohmann/json.hpp"

namespace gpuLaunch {
using Environment=std::map<std::string,std::string>;
inline constexpr const char* renderDeviceUuid="MUXLESS_RENDER_DEVICE_UUID";
struct Plan {std::string name,selector,ids,driver,uuid;int driverId{};bool systemDrivers=false;std::string discovery;};
inline std::string pciSelector(const nlohmann::json&gpu){
 if(!gpu.value("has_pci",false))return {};
 auto domain=gpu.value("pci_domain",0u),bus=gpu.value("pci_bus",0u),device=gpu.value("pci_device",0u),function=gpu.value("pci_function",0u);
 if(domain>65535||bus>255||device>31||function>7)throw std::runtime_error("Invalid GPU PCI identity");
 char text[40];snprintf(text,sizeof(text),"pci-%04x_%02x_%02x_%x",domain,bus,device,function);return text;
}
inline Plan plan(const nlohmann::json&inventory){
 if(!inventory.contains("devices")||!inventory["devices"].is_array())throw std::runtime_error("Invalid GPU inventory");
 std::vector<Plan>candidates;
 for(const auto&gpu:inventory["devices"]){
  if(gpu.value("type",-1)!=2)continue; // Only VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU.
  char ids[32];snprintf(ids,sizeof(ids),"%04x:%04x",gpu.value("vendor",0u),gpu.value("device",0u));
  Plan p{gpu.value("name",std::string("GPU")),pciSelector(gpu),ids,gpu.value("driver_name",std::string()),gpu.value("device_uuid",std::string()),gpu.value("driver_id",0)};
  if(p.uuid.size()!=32||p.uuid.find_first_not_of("0123456789abcdef")!=std::string::npos||p.uuid.find_first_not_of('0')==std::string::npos){
   std::fprintf(stderr,"Muxless VR Bridge: skipping %s: its driver reports no valid Vulkan device UUID\n",p.name.c_str());continue;
  }
  if(p.selector.empty())p.selector=p.ids;
  candidates.push_back(p);
 }
 if(candidates.empty())throw std::runtime_error("No discrete Vulkan GPU is visible. Refusing to render on an integrated or software GPU");
 // An explicit device from the parent launcher holds across Steam's processes;
 // otherwise an inherited desktop GPU preference is honoured when it names a dGPU.
 std::sort(candidates.begin(),candidates.end(),[](const Plan&a,const Plan&b){return a.selector==b.selector?a.uuid<b.uuid:a.selector<b.selector;});
 if(const char*requested=getenv(renderDeviceUuid);requested&&*requested){
  for(const auto&p:candidates)if(p.uuid==requested)return p;
  throw std::runtime_error("Requested render device UUID is not visible as a discrete Vulkan GPU");
 }
 if(const char*requested=getenv("DRI_PRIME")){
  std::string selector=requested;if(!selector.empty()&&selector.back()=='!')selector.pop_back();
  for(const auto&p:candidates)if(p.selector==selector||p.ids==selector)return p;
  // DRI_PRIME is inherited by ordinary desktop sessions too. An integrated
  // selection is not a request for a particular discrete GPU: replace it with
  // our discrete selection instead of misreporting the visible iGPU as missing.
  for(const auto&gpu:inventory["devices"]){
   if(gpu.value("type",-1)!=1)continue; // VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU.
   char ids[32];snprintf(ids,sizeof(ids),"%04x:%04x",gpu.value("vendor",0u),gpu.value("device",0u));
   if(selector==pciSelector(gpu)||selector==ids){
    std::fprintf(stderr,"Muxless VR Bridge: inherited DRI_PRIME selects an integrated GPU; using discrete GPU %s (%s) instead\n",candidates.front().name.c_str(),candidates.front().selector.c_str());
    return candidates.front();
   }
  }
  if(selector.rfind("pci-",0)==0||selector.find(':')!=std::string::npos)
   throw std::runtime_error("Requested discrete GPU "+selector+" is not visible; refusing to select a different GPU");
 }
 return candidates.front();
}
inline Plan detect(const std::filesystem::path&probe){
 std::string failures;
 for(bool systemDrivers:{false,true}){
  if(systemDrivers&&!gpuInventory::restricted())break;
  auto result=boundedCommand({probe.string(),systemDrivers?"--gpus-system":"--gpus"},std::chrono::seconds(15),false);
  try{
   if(result.first)throw std::runtime_error("GPU probe failed");
   auto inventory=nlohmann::json::parse(result.second);auto selected=plan(inventory);
   selected.systemDrivers=systemDrivers;selected.discovery=inventory.dump();
   if(systemDrivers)selected.discovery="Inherited driver restriction hid the discrete GPU; using system discovery. Initial attempt: "+failures+" System inventory: "+selected.discovery;
   return selected;
  }catch(const std::exception&e){
   failures+=(systemDrivers?"System discovery: ":"Inherited driver discovery: ")+std::string(e.what())+"; probe exit="+std::to_string(result.first)+"; "+result.second.substr(0,12000)+"\n";
  }
 }
 throw std::runtime_error("Cannot select a discrete rendering GPU; no integrated fallback was used. "+failures);
}
inline Environment settings(const Plan&p){
 // Favor the intended model while still exposing the display-owning device.
 // The Vulkan adapter verifies the physical device UUID at startup.
 auto separator=p.ids.find(':');
 Environment environment{{renderDeviceUuid,p.uuid},{"VK_LOADER_DEVICE_SELECT","0x"+p.ids.substr(0,separator)+":0x"+p.ids.substr(separator+1)}};
 // Steam's OpenGL surfaces must also use the render GPU for texture sharing.
 // Select it without hiding any devices from Vulkan enumeration.
 if(p.driverId==VK_DRIVER_ID_NVIDIA_PROPRIETARY){
  environment["__NV_PRIME_RENDER_OFFLOAD"]="1";
  environment["__GLX_VENDOR_LIBRARY_NAME"]="nvidia";
 }else if(p.selector.rfind("pci-",0)==0){
  // The OpenGL driver can be Mesa even when Vulkan uses a different ICD.
  environment["DRI_PRIME"]=p.selector;
 }
 return environment;
}
inline void apply(const Plan&p){
 if(p.systemDrivers)gpuInventory::clearDrivers();
 for(auto name:gpuInventory::preferences)unsetenv(name);
 for(const auto&e:settings(p))if(setenv(e.first.c_str(),e.second.c_str(),1))throw std::runtime_error("Cannot set GPU launch environment");
}
inline bool compatible(const Environment&e,const Plan&p){
 auto get=[&](const char*name){auto i=e.find(name);return i==e.end()?std::string():i->second;};
 if(p.systemDrivers)for(auto name:gpuInventory::driverOverrides)if(!get(name).empty())return false;
 const auto expected=settings(p);
 for(auto name:gpuInventory::preferences)if(!expected.count(name)&&!get(name).empty())return false;
 for(const auto&[name,value]:expected)if(get(name.c_str())!=value)return false;
 return true;
}
}
