// SteamVR runtime repairs as a Vulkan layer; no dependency on Muxless VR Bridge's core.
#include <vulkan/vk_layer.h>
#include "patch_config.hpp"
#include <cstdio>
#include <cstring>
#include <fstream>
#include <execinfo.h>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <unistd.h>
#include "descriptor_arena.hpp"
#include "transfer_ring.hpp"
#include "native_upload.hpp"
#include "shared_resource_release.hpp"
#include "overlay_texture_release.hpp"
#include "room_setup_exit.hpp"
#include "input_high_water_mark.hpp"
#include <atomic>
namespace {
struct Instance {VkInstance handle;PFN_vkGetInstanceProcAddr gipa;};
// The next layer's functions the transfer-ring hooks call, resolved once per
// device. An extension alias is resolved by its own name: [core, KHR].
struct RingCalls {
 PFN_vkCreateBuffer createBuffer;PFN_vkBindBufferMemory bindBuffer;PFN_vkMapMemory map;PFN_vkDestroyBuffer destroyBuffer;PFN_vkUnmapMemory unmap;PFN_vkFreeMemory freeMemory;
 PFN_vkAllocateCommandBuffers allocateCommands;PFN_vkFreeCommandBuffers freeCommands;PFN_vkResetCommandBuffer resetCommands;PFN_vkResetCommandPool resetCommandPool;PFN_vkDestroyCommandPool destroyCommandPool;
 PFN_vkBeginCommandBuffer begin;PFN_vkEndCommandBuffer end;PFN_vkCmdCopyBuffer copy;PFN_vkCmdCopyBufferToImage image;PFN_vkCmdExecuteCommands execute;
 PFN_vkQueueSubmit submit;PFN_vkCreateFence createFence;PFN_vkDestroyFence destroyFence;
 PFN_vkQueueSubmit2 submit2[2];PFN_vkCmdCopyBuffer2 copy2[2];PFN_vkCmdCopyBufferToImage2 image2[2];
};
struct Device {VkDevice handle;PFN_vkGetDeviceProcAddr gdpa;PFN_vkCreateDescriptorPool createPool;PFN_vkDestroyDevice destroy;std::shared_ptr<DescriptorArena> arena;std::shared_ptr<TransferRing> ring;RingCalls next{};};
struct Pool {uint32_t limit=0;uint64_t live=0,allocations=0,frees=0,resets=0;};
struct Usage {std::mutex lock;std::unordered_map<VkDescriptorPool,Pool>pools;std::unordered_map<VkDescriptorSet,VkDescriptorPool>sets;};
// Never destroyed: Vulkan calls can arrive while the process exits. A device's
// entry is stable until vkDestroyDevice, which Vulkan orders after its last use.
auto&mutex=*new std::mutex;
auto&usage=*new std::unordered_map<void*,std::shared_ptr<Usage>>;
auto&instances=*new std::unordered_map<void*,Instance>;
auto&devices=*new std::unordered_map<void*,std::unique_ptr<Device>>;
// Queues and command buffers share their device's dispatch key.
template<class T> void* key(T h){return *reinterpret_cast<void**>(h);}
const std::string&processName(){
 static const std::string name=[](){
  char path[4096];
  auto count=readlink("/proc/self/exe",path,sizeof(path)-1);
  if(count<0||count>=ssize_t(sizeof(path)-1))return std::string();
  path[count]=0;
  const char*slash=std::strrchr(path,'/');
  return std::string(slash?slash+1:path);
 }();
 return name;
}
bool inCompositor(){
 static const bool result=processName()=="vrcompositor"||processName()=="vrcompositor.real";
 return result;
}
bool configured(const char*filename){
 std::ifstream file(patchConfigDirectory()+"/"+filename);
 std::string value;
 std::getline(file,value);
 return value=="1";
}
bool patchSelected(const char*filename){return inCompositor()&&configured(filename);}
// Room Setup creates its own instance before Mono loads the assembly, and
// SteamVR's client library creates another after; repair at the first one
// that finds it loaded.
void repairRoomSetup(){
 static auto&lock=*new std::mutex;static bool settled=false,waiting=false;
 std::lock_guard<std::mutex>guard(lock);
 if(settled||processName()!="steamvr_room_setup"||!configured(steamvrPatches::roomSetupExit.file))return;
 const auto result=steamvrRoomSetup::install();
 if(result==steamvrRoomSetup::Result::pending&&std::exchange(waiting,true))return;
 settled=result!=steamvrRoomSetup::Result::pending;
 std::fprintf(stderr,"STEAMVR_PATCHES room_setup_exit=%s\n",steamvrRoomSetup::describe(result));
}
bool descriptorEnabled(){
 static const bool enabled=patchSelected(steamvrPatches::descriptorArena.file);
 return enabled;
}
bool ringEnabled(){
 static const bool enabled=patchSelected(steamvrPatches::transferRing.file);
 return enabled;
}
// Optional diagnostic: logs descriptor pool and set traffic. Off by default.
bool observerEnabled(){
 static const bool enabled=patchSelected("descriptor-observer.enabled");
 return enabled;
}
Instance instanceFor(VkPhysicalDevice h){std::lock_guard<std::mutex>lock(mutex);return instances.at(key(h));}
template<class T> Device&deviceFor(T h){std::lock_guard<std::mutex>lock(mutex);return *devices.at(key(h));}
std::shared_ptr<Usage> usageFor(VkDevice d){std::lock_guard<std::mutex>lock(mutex);auto&u=usage[key(d)];if(!u)u=std::make_shared<Usage>();return u;}
#include "shader_adapter.hpp"
// SteamVR's client creates command pools for its renderer right after it
// loads and before a game's input runs; repair at the first one that finds it.
std::atomic<bool> inputSettled{false};
VKAPI_ATTR VkResult VKAPI_CALL inputCreateCommandPool(VkDevice d,const VkCommandPoolCreateInfo*c,const VkAllocationCallbacks*a,VkCommandPool*out){
 auto result=reinterpret_cast<PFN_vkCreateCommandPool>(deviceFor(d).gdpa(d,"vkCreateCommandPool"))(d,c,a,out);
 if(inputSettled.load(std::memory_order_acquire))return result;
 static auto&lock=*new std::mutex;std::lock_guard<std::mutex>guard(lock);
 if(inputSettled.load(std::memory_order_relaxed))return result;
 const auto repair=inputHighWaterMark::install();
 if(repair==inputHighWaterMark::Result::pending)return result;
 inputSettled.store(true,std::memory_order_release);
 std::fprintf(stderr,"STEAMVR_PATCHES input_high_water_mark=%s\n",inputHighWaterMark::describe(repair));
 return result;
}
bool inputEnabled(){
 static const bool enabled=configured(steamvrPatches::inputHighWaterMark.file);
 return enabled;
}
VKAPI_ATTR VkResult VKAPI_CALL createPool(VkDevice d,const VkDescriptorPoolCreateInfo*c,const VkAllocationCallbacks*a,VkDescriptorPool*out){
 auto&ds=deviceFor(d);auto result=ds.createPool(d,c,a,out);
 if(result==VK_SUCCESS&&ds.arena){try{ds.arena->track(*out,*c,a);}catch(const std::bad_alloc&){reinterpret_cast<PFN_vkDestroyDescriptorPool>(ds.gdpa(d,"vkDestroyDescriptorPool"))(d,*out,a);*out=VK_NULL_HANDLE;return VK_ERROR_OUT_OF_HOST_MEMORY;}}
 if(!observerEnabled())return result;
 if(result==VK_SUCCESS){auto u=usageFor(d);std::lock_guard<std::mutex>lock(u->lock);u->pools[*out].limit=c->maxSets;
  std::fprintf(stderr,"STEAMVR_OBSERVER pool-created pool=%p max_sets=%u flags=%u pnext=%d\n",(void*)*out,c->maxSets,c->flags,c->pNext!=nullptr);
  for(unsigned i=0;i<c->poolSizeCount;i++)std::fprintf(stderr,"STEAMVR_OBSERVER pool-capacity pool=%p type=%u count=%u\n",(void*)*out,c->pPoolSizes[i].type,c->pPoolSizes[i].descriptorCount);
 }return result;
}
VKAPI_ATTR VkResult VKAPI_CALL allocate(VkDevice d,const VkDescriptorSetAllocateInfo*c,VkDescriptorSet*out){
 if(!observerEnabled()){auto&ds=deviceFor(d);return ds.arena?ds.arena->allocate(c,out):reinterpret_cast<PFN_vkAllocateDescriptorSets>(ds.gdpa(d,"vkAllocateDescriptorSets"))(d,c,out);}
 auto u=usageFor(d);uint64_t before=0;{std::lock_guard<std::mutex>lock(u->lock);before=u->pools[c->descriptorPool].live;}
 auto&ds=deviceFor(d);auto result=ds.arena?ds.arena->allocate(c,out):reinterpret_cast<PFN_vkAllocateDescriptorSets>(ds.gdpa(d,"vkAllocateDescriptorSets"))(d,c,out);
 {std::lock_guard<std::mutex>lock(u->lock);auto&p=u->pools[c->descriptorPool];
  if(result==VK_SUCCESS){for(unsigned i=0;i<c->descriptorSetCount;i++){u->sets[out[i]]=c->descriptorPool;std::fprintf(stderr,"STEAMVR_SET allocate set=%p pool=%p layout=%p\n",(void*)out[i],(void*)c->descriptorPool,(void*)c->pSetLayouts[i]);}p.live+=c->descriptorSetCount;p.allocations+=c->descriptorSetCount;}
  std::fprintf(stderr,"STEAMVR_OBSERVER allocate pool=%p before=%llu request=%u after=%llu limit=%u total_allocated=%llu total_freed=%llu resets=%llu result=%d\n",(void*)c->descriptorPool,(unsigned long long)before,c->descriptorSetCount,(unsigned long long)p.live,p.limit,(unsigned long long)p.allocations,(unsigned long long)p.frees,(unsigned long long)p.resets,int(result));
 }
 if(result!=VK_SUCCESS){void*frames[24];auto n=backtrace(frames,24);std::fprintf(stderr,"STEAMVR_OBSERVER allocation-failure-backtrace\n");backtrace_symbols_fd(frames,n,2);}
 return result;
}
VKAPI_ATTR VkResult VKAPI_CALL freeSets(VkDevice d,VkDescriptorPool pool,uint32_t count,const VkDescriptorSet*sets){
 if(!observerEnabled()){auto&ds=deviceFor(d);return ds.arena?ds.arena->free(pool,count,sets):reinterpret_cast<PFN_vkFreeDescriptorSets>(ds.gdpa(d,"vkFreeDescriptorSets"))(d,pool,count,sets);}
 auto&ds=deviceFor(d);auto result=ds.arena?ds.arena->free(pool,count,sets):reinterpret_cast<PFN_vkFreeDescriptorSets>(ds.gdpa(d,"vkFreeDescriptorSets"))(d,pool,count,sets);
 if(result==VK_SUCCESS){auto u=usageFor(d);std::lock_guard<std::mutex>lock(u->lock);auto&p=u->pools[pool];
  for(unsigned i=0;i<count;i++){std::fprintf(stderr,"STEAMVR_SET free set=%p pool=%p\n",(void*)sets[i],(void*)pool);}
  for(unsigned i=0;i<count;i++)if(u->sets.erase(sets[i])){if(p.live)p.live--;p.frees++;}
  std::fprintf(stderr,"STEAMVR_OBSERVER free pool=%p count=%u after=%llu\n",(void*)pool,count,(unsigned long long)p.live);
 }
 if(result==VK_SUCCESS){void*stack[16];auto n=backtrace(stack,16);std::fprintf(stderr,"STEAMVR_OBSERVER free-backtrace\n");backtrace_symbols_fd(stack,n,2);}
 return result;
}
VKAPI_ATTR VkResult VKAPI_CALL resetPool(VkDevice d,VkDescriptorPool pool,VkDescriptorPoolResetFlags flags){
 if(!observerEnabled()){auto&ds=deviceFor(d);return ds.arena?ds.arena->reset(pool,flags):reinterpret_cast<PFN_vkResetDescriptorPool>(ds.gdpa(d,"vkResetDescriptorPool"))(d,pool,flags);}
 auto&ds=deviceFor(d);auto result=ds.arena?ds.arena->reset(pool,flags):reinterpret_cast<PFN_vkResetDescriptorPool>(ds.gdpa(d,"vkResetDescriptorPool"))(d,pool,flags);
 if(result==VK_SUCCESS){auto u=usageFor(d);std::lock_guard<std::mutex>lock(u->lock);auto&p=u->pools[pool];p.live=0;p.resets++;
  for(auto i=u->sets.begin();i!=u->sets.end();)if(i->second==pool)i=u->sets.erase(i);else ++i;
  std::fprintf(stderr,"STEAMVR_OBSERVER reset pool=%p\n",(void*)pool);
 }return result;
}
VKAPI_ATTR void VKAPI_CALL destroyPool(VkDevice d,VkDescriptorPool pool,const VkAllocationCallbacks*a){
 auto&ds=deviceFor(d);if(ds.arena)ds.arena->destroy(pool,a);else reinterpret_cast<PFN_vkDestroyDescriptorPool>(ds.gdpa(d,"vkDestroyDescriptorPool"))(d,pool,a);
 if(!observerEnabled())return;
 auto u=usageFor(d);std::lock_guard<std::mutex>lock(u->lock);u->pools.erase(pool);
 for(auto i=u->sets.begin();i!=u->sets.end();)if(i->second==pool)i=u->sets.erase(i);else ++i;
 std::fprintf(stderr,"STEAMVR_OBSERVER destroy-pool pool=%p\n",(void*)pool);
}
VKAPI_ATTR VkResult VKAPI_CALL createView(VkDevice d,const VkImageViewCreateInfo*c,const VkAllocationCallbacks*a,VkImageView*out){
 auto r=reinterpret_cast<PFN_vkCreateImageView>(deviceFor(d).gdpa(d,"vkCreateImageView"))(d,c,a,out);
 if(r==VK_SUCCESS)std::fprintf(stderr,"STEAMVR_RESOURCE view-create view=%p image=%p\n",(void*)*out,(void*)c->image);
 return r;
}
VKAPI_ATTR void VKAPI_CALL destroyView(VkDevice d,VkImageView view,const VkAllocationCallbacks*a){
 std::fprintf(stderr,"STEAMVR_RESOURCE view-destroy view=%p\n",(void*)view);
 reinterpret_cast<PFN_vkDestroyImageView>(deviceFor(d).gdpa(d,"vkDestroyImageView"))(d,view,a);
}
VKAPI_ATTR void VKAPI_CALL updateSets(VkDevice d,uint32_t count,const VkWriteDescriptorSet*w,uint32_t copies,const VkCopyDescriptorSet*c){
 for(unsigned i=0;i<count;i++){
  if(w[i].descriptorType==VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE||w[i].descriptorType==VK_DESCRIPTOR_TYPE_STORAGE_IMAGE||w[i].descriptorType==VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER){
   for(unsigned j=0;j<w[i].descriptorCount;j++)std::fprintf(stderr,"STEAMVR_RESOURCE set-image set=%p binding=%u view=%p\n",(void*)w[i].dstSet,w[i].dstBinding,(void*)w[i].pImageInfo[j].imageView);
  }
 }
 reinterpret_cast<PFN_vkUpdateDescriptorSets>(deviceFor(d).gdpa(d,"vkUpdateDescriptorSets"))(d,count,w,copies,c);
}
VKAPI_ATTR VkResult VKAPI_CALL ringCreateBuffer(VkDevice h,const VkBufferCreateInfo*c,const VkAllocationCallbacks*a,VkBuffer*out){auto&d=deviceFor(h);auto r=d.next.createBuffer(h,c,a,out);if(r==VK_SUCCESS&&d.ring)d.ring->created(*out,*c);return r;}
VKAPI_ATTR VkResult VKAPI_CALL ringBindBuffer(VkDevice h,VkBuffer b,VkDeviceMemory m,VkDeviceSize o){auto&d=deviceFor(h);auto r=d.next.bindBuffer(h,b,m,o);if(r==VK_SUCCESS&&d.ring)d.ring->bound(b,m,o);return r;}
VKAPI_ATTR VkResult VKAPI_CALL ringMap(VkDevice h,VkDeviceMemory m,VkDeviceSize o,VkDeviceSize z,VkMemoryMapFlags f,void**out){auto&d=deviceFor(h);auto r=d.next.map(h,m,o,z,f,out);if(r==VK_SUCCESS&&d.ring){if(d.ring->mapped(m,o,z,out)&&nativeUpload::installed())nativeUpload::track(reinterpret_cast<uintptr_t>(out),d.ring);}return r;}
// Ring state for a handle is dropped before the driver frees it, so a thread
// that gets the handle back from the driver starts with clean state.
VKAPI_ATTR void VKAPI_CALL ringDestroyBuffer(VkDevice h,VkBuffer b,const VkAllocationCallbacks*a){auto&d=deviceFor(h);if(d.ring)d.ring->destroyed(b);d.next.destroyBuffer(h,b,a);}
VKAPI_ATTR void VKAPI_CALL ringUnmap(VkDevice h,VkDeviceMemory m){auto&d=deviceFor(h);if(d.ring)d.ring->unmapped(m);d.next.unmap(h,m);}
VKAPI_ATTR void VKAPI_CALL ringFreeMemory(VkDevice h,VkDeviceMemory m,const VkAllocationCallbacks*a){auto&d=deviceFor(h);if(d.ring)d.ring->unmapped(m);d.next.freeMemory(h,m,a);}
VKAPI_ATTR void VKAPI_CALL ringFreeCommands(VkDevice h,VkCommandPool pool,uint32_t n,const VkCommandBuffer*c){auto&d=deviceFor(h);if(d.ring)d.ring->discarded(n,c,true);d.next.freeCommands(h,pool,n,c);}
VKAPI_ATTR void VKAPI_CALL ringDestroyCommandPool(VkDevice h,VkCommandPool p,const VkAllocationCallbacks*a){auto&d=deviceFor(h);if(d.ring)d.ring->poolReset(p,true);d.next.destroyCommandPool(h,p,a);}
VKAPI_ATTR VkResult VKAPI_CALL ringAllocateCommands(VkDevice h,const VkCommandBufferAllocateInfo*i,VkCommandBuffer*out){auto&d=deviceFor(h);auto r=d.next.allocateCommands(h,i,out);if(r==VK_SUCCESS&&d.ring)d.ring->allocated(i->commandPool,i->commandBufferCount,out);return r;}
VKAPI_ATTR VkResult VKAPI_CALL ringResetCommands(VkCommandBuffer c,VkCommandBufferResetFlags flags){auto&d=deviceFor(c);auto r=d.next.resetCommands(c,flags);if(r==VK_SUCCESS&&d.ring)d.ring->discarded(1,&c);return r;}
VKAPI_ATTR VkResult VKAPI_CALL ringResetCommandPool(VkDevice h,VkCommandPool p,VkCommandPoolResetFlags flags){auto&d=deviceFor(h);auto r=d.next.resetCommandPool(h,p,flags);if(r==VK_SUCCESS&&d.ring)d.ring->poolReset(p,false);return r;}
VKAPI_ATTR VkResult VKAPI_CALL ringBegin(VkCommandBuffer c,const VkCommandBufferBeginInfo*i){auto&d=deviceFor(c);auto r=d.next.begin(c,i);if(r==VK_SUCCESS&&d.ring)d.ring->begin(c,i->flags);return r;}
VKAPI_ATTR VkResult VKAPI_CALL ringEnd(VkCommandBuffer c){auto&d=deviceFor(c);auto r=d.next.end(c);if(r==VK_SUCCESS&&d.ring)d.ring->ended(c);return r;}
VKAPI_ATTR void VKAPI_CALL ringCopy(VkCommandBuffer c,VkBuffer src,VkBuffer dst,uint32_t n,const VkBufferCopy*r){auto&d=deviceFor(c);if(d.ring)for(uint32_t i=0;i<n;i++)d.ring->copy(c,src,r[i].srcOffset>UINT64_MAX-r[i].size?UINT64_MAX:r[i].srcOffset+r[i].size);d.next.copy(c,src,dst,n,r);}
VKAPI_ATTR void VKAPI_CALL ringImage(VkCommandBuffer c,VkBuffer src,VkImage dst,VkImageLayout l,uint32_t n,const VkBufferImageCopy*r){auto&d=deviceFor(c);if(d.ring)d.ring->copy(c,src,UINT64_MAX);d.next.image(c,src,dst,l,n,r);}
VKAPI_ATTR void VKAPI_CALL ringExecute(VkCommandBuffer c,uint32_t n,const VkCommandBuffer*cmds){auto&d=deviceFor(c);if(d.ring)d.ring->unsupported();d.next.execute(c,n,cmds);}
template<bool Khr> VkResult submit2(VkQueue q,uint32_t n,const VkSubmitInfo2*i,VkFence f){auto&d=deviceFor(q);if(d.ring)d.ring->unsupported();return d.next.submit2[Khr](q,n,i,f);}
// The *2 copies stop the ring, but a spill they read from must still outlive the recording.
template<bool Khr> void copy2(VkCommandBuffer c,const VkCopyBufferInfo2*i){auto&d=deviceFor(c);if(d.ring){d.ring->copy(c,i->srcBuffer,UINT64_MAX);d.ring->unsupported();}d.next.copy2[Khr](c,i);}
template<bool Khr> void image2(VkCommandBuffer c,const VkCopyBufferToImageInfo2*i){auto&d=deviceFor(c);if(d.ring){d.ring->copy(c,i->srcBuffer,UINT64_MAX);d.ring->unsupported();}d.next.image2[Khr](c,i);}
VKAPI_ATTR VkResult VKAPI_CALL ringSubmit2(VkQueue q,uint32_t n,const VkSubmitInfo2*i,VkFence f){return submit2<false>(q,n,i,f);}
VKAPI_ATTR VkResult VKAPI_CALL ringSubmit2KHR(VkQueue q,uint32_t n,const VkSubmitInfo2*i,VkFence f){return submit2<true>(q,n,i,f);}
VKAPI_ATTR void VKAPI_CALL ringCopy2(VkCommandBuffer c,const VkCopyBufferInfo2*i){copy2<false>(c,i);}
VKAPI_ATTR void VKAPI_CALL ringCopy2KHR(VkCommandBuffer c,const VkCopyBufferInfo2*i){copy2<true>(c,i);}
VKAPI_ATTR void VKAPI_CALL ringImage2(VkCommandBuffer c,const VkCopyBufferToImageInfo2*i){image2<false>(c,i);}
VKAPI_ATTR void VKAPI_CALL ringImage2KHR(VkCommandBuffer c,const VkCopyBufferToImageInfo2*i){image2<true>(c,i);}
VKAPI_ATTR VkResult VKAPI_CALL ringSubmit(VkQueue q,uint32_t n,const VkSubmitInfo*i,VkFence f){
 auto&d=deviceFor(q);bool touched=d.ring&&d.ring->touches(n,i);
 VkFence completion=VK_NULL_HANDLE;
 if(touched){VkFenceCreateInfo c{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,nullptr,0};if(d.next.createFence(d.handle,&c,nullptr,&completion)!=VK_SUCCESS){d.ring->failed();touched=false;}}
 auto result=d.next.submit(q,n,i,touched&&!f?completion:f);
 if(touched){auto checkpoint=result;if(result==VK_SUCCESS&&f)checkpoint=d.next.submit(q,0,nullptr,completion);
  if(checkpoint==VK_SUCCESS)d.ring->submitted(q,n,i,completion);
  else{d.ring->failed();d.next.destroyFence(d.handle,completion,nullptr);}}
 return result;
}
PFN_vkVoidFunction observationHook(const char*n){
 if(!std::strcmp(n,"vkCreateCommandPool")&&inputEnabled()&&!inputSettled.load(std::memory_order_relaxed))
  return reinterpret_cast<PFN_vkVoidFunction>(inputCreateCommandPool);
 if(!inCompositor())return nullptr;
 if(auto shader=ShaderAdapter::hook(n))return shader;
 #define OBS(name,fn) if(!std::strcmp(n,name))return reinterpret_cast<PFN_vkVoidFunction>(fn)
 if(ringEnabled()){
 OBS("vkCreateBuffer",ringCreateBuffer);OBS("vkBindBufferMemory",ringBindBuffer);OBS("vkMapMemory",ringMap);OBS("vkDestroyBuffer",ringDestroyBuffer);OBS("vkUnmapMemory",ringUnmap);
 OBS("vkFreeMemory",ringFreeMemory);OBS("vkQueueSubmit2",ringSubmit2);OBS("vkQueueSubmit2KHR",ringSubmit2KHR);OBS("vkCmdCopyBuffer2",ringCopy2);OBS("vkCmdCopyBuffer2KHR",ringCopy2KHR);OBS("vkCmdCopyBufferToImage2",ringImage2);OBS("vkCmdCopyBufferToImage2KHR",ringImage2KHR);
 OBS("vkAllocateCommandBuffers",ringAllocateCommands);OBS("vkFreeCommandBuffers",ringFreeCommands);OBS("vkResetCommandBuffer",ringResetCommands);OBS("vkResetCommandPool",ringResetCommandPool);OBS("vkDestroyCommandPool",ringDestroyCommandPool);
 OBS("vkBeginCommandBuffer",ringBegin);OBS("vkEndCommandBuffer",ringEnd);OBS("vkCmdCopyBuffer",ringCopy);OBS("vkCmdCopyBufferToImage",ringImage);OBS("vkQueueSubmit",ringSubmit);OBS("vkCmdExecuteCommands",ringExecute);
 }
 if(descriptorEnabled()){
 if(observerEnabled()){OBS("vkCreateImageView",createView);OBS("vkDestroyImageView",destroyView);OBS("vkUpdateDescriptorSets",updateSets);}
 OBS("vkCreateDescriptorPool",createPool);OBS("vkAllocateDescriptorSets",allocate);OBS("vkFreeDescriptorSets",freeSets);OBS("vkResetDescriptorPool",resetPool);OBS("vkDestroyDescriptorPool",destroyPool);
 }
 #undef OBS
 return nullptr;
}
VKAPI_ATTR void VKAPI_CALL destroyDevice(VkDevice d,const VkAllocationCallbacks*a){
 std::unique_ptr<Device> state;
 {std::lock_guard<std::mutex>lock(mutex);auto i=devices.find(key(d));if(i==devices.end())return;state=std::move(i->second);devices.erase(i);usage.erase(key(d));}
 ShaderAdapter::cleanup(d);if(state->ring){nativeUpload::forget(state->ring);state->ring->cleanup();}
 state->destroy(d,a);
}
VKAPI_ATTR void VKAPI_CALL destroyInstance(VkInstance h,const VkAllocationCallbacks*a){
 Instance state;{std::lock_guard<std::mutex>lock(mutex);state=instances.at(key(h));instances.erase(key(h));}
 reinterpret_cast<PFN_vkDestroyInstance>(state.gipa(h,"vkDestroyInstance"))(h,a);
}
VKAPI_ATTR VkResult VKAPI_CALL createInstance(const VkInstanceCreateInfo*c,const VkAllocationCallbacks*a,VkInstance*out){
 auto*chain=reinterpret_cast<VkLayerInstanceCreateInfo*>(const_cast<void*>(c->pNext));
 while(chain&&(chain->sType!=VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO||chain->function!=VK_LAYER_LINK_INFO))chain=reinterpret_cast<VkLayerInstanceCreateInfo*>(const_cast<void*>(chain->pNext));
 if(!chain)return VK_ERROR_INITIALIZATION_FAILED;
 auto next=chain->u.pLayerInfo->pfnNextGetInstanceProcAddr;chain->u.pLayerInfo=chain->u.pLayerInfo->pNext;
 auto result=reinterpret_cast<PFN_vkCreateInstance>(next(VK_NULL_HANDLE,"vkCreateInstance"))(c,a,out);
 // SteamVR's client library creates an instance in Steam's web helper too.
 // A repair that fails (even out of memory) stays inactive; the instance is unaffected.
 if(result==VK_SUCCESS)try{
  if(processName()=="steamwebhelper"&&configured(steamvrPatches::overlayTextureRelease.file)&&!overlayTextureRelease::install())
   std::fputs("STEAMWEBHELPER_OVERLAY_TEXTURE operation not recognized; repair inactive\n",stderr);
  repairRoomSetup();
 }catch(...){std::fputs("STEAMVR_PATCHES instance-time repair failed; inactive\n",stderr);}
 if(result==VK_SUCCESS){std::lock_guard<std::mutex>lock(mutex);instances[key(*out)]={*out,next};}return result;
}
VKAPI_ATTR VkResult VKAPI_CALL createDevice(VkPhysicalDevice h,const VkDeviceCreateInfo*c,const VkAllocationCallbacks*a,VkDevice*out){
 auto*chain=reinterpret_cast<VkLayerDeviceCreateInfo*>(const_cast<void*>(c->pNext));
 while(chain&&(chain->sType!=VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO||chain->function!=VK_LAYER_LINK_INFO))chain=reinterpret_cast<VkLayerDeviceCreateInfo*>(const_cast<void*>(chain->pNext));
 if(!chain)return VK_ERROR_INITIALIZATION_FAILED;
 auto gipa=chain->u.pLayerInfo->pfnNextGetInstanceProcAddr;auto gdpa=chain->u.pLayerInfo->pfnNextGetDeviceProcAddr;chain->u.pLayerInfo=chain->u.pLayerInfo->pNext;
 auto state=instanceFor(h);auto result=reinterpret_cast<PFN_vkCreateDevice>(gipa(state.handle,"vkCreateDevice"))(h,c,a,out);
 if(result!=VK_SUCCESS)return result;
 try{
  auto d=std::make_unique<Device>();d->handle=*out;d->gdpa=gdpa;
  const auto get=[&](auto&f,const char*name){f=reinterpret_cast<std::decay_t<decltype(f)>>(gdpa(*out,name));};
  get(d->createPool,"vkCreateDescriptorPool");get(d->destroy,"vkDestroyDevice");
  if(descriptorEnabled()){
   DescriptorArena::Driver driver{*out,d->createPool};
   get(driver.destroy,"vkDestroyDescriptorPool");get(driver.allocate,"vkAllocateDescriptorSets");get(driver.free,"vkFreeDescriptorSets");get(driver.reset,"vkResetDescriptorPool");
   d->arena=std::make_shared<DescriptorArena>(driver);
  }
  if(ringEnabled()){
   auto&n=d->next;
   get(n.createBuffer,"vkCreateBuffer");get(n.bindBuffer,"vkBindBufferMemory");get(n.map,"vkMapMemory");get(n.destroyBuffer,"vkDestroyBuffer");get(n.unmap,"vkUnmapMemory");get(n.freeMemory,"vkFreeMemory");
   get(n.allocateCommands,"vkAllocateCommandBuffers");get(n.freeCommands,"vkFreeCommandBuffers");get(n.resetCommands,"vkResetCommandBuffer");get(n.resetCommandPool,"vkResetCommandPool");get(n.destroyCommandPool,"vkDestroyCommandPool");
   get(n.begin,"vkBeginCommandBuffer");get(n.end,"vkEndCommandBuffer");get(n.copy,"vkCmdCopyBuffer");get(n.image,"vkCmdCopyBufferToImage");get(n.execute,"vkCmdExecuteCommands");
   get(n.submit,"vkQueueSubmit");get(n.createFence,"vkCreateFence");get(n.destroyFence,"vkDestroyFence");
   get(n.submit2[0],"vkQueueSubmit2");get(n.submit2[1],"vkQueueSubmit2KHR");get(n.copy2[0],"vkCmdCopyBuffer2");get(n.copy2[1],"vkCmdCopyBuffer2KHR");get(n.image2[0],"vkCmdCopyBufferToImage2");get(n.image2[1],"vkCmdCopyBufferToImage2KHR");
   VkPhysicalDeviceMemoryProperties memory{};
   reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(gipa(state.handle,"vkGetPhysicalDeviceMemoryProperties"))(h,&memory);
   d->ring=std::make_shared<TransferRing>(TransferRing::Driver{*out,gdpa,memory});
   if(!nativeUpload::install())std::fprintf(stderr,"STEAMVR_RING uploader signature not recognized; retirement only\n");
  }
  if(patchSelected(steamvrPatches::sharedResourceRelease.file)&&!sharedResourceRelease::install())
   std::fprintf(stderr,"STEAMVR_SHARED_RESOURCE compositor operation not recognized; repair inactive\n");
  const bool shader=inCompositor()&&ShaderAdapter::enabled();
  if(inCompositor())
   std::fprintf(stderr,"STEAMVR_PATCHES descriptors=%d transfer_ring=%d shader=%d native_upload=%d\n",
                bool(d->arena),bool(d->ring),shader,bool(d->ring)&&nativeUpload::installed());
  if(shader)ShaderAdapter::registerDevice(*out,gdpa);
  std::lock_guard<std::mutex>lock(mutex);devices.emplace(key(*out),std::move(d));
 }catch(const std::bad_alloc&){
  ShaderAdapter::cleanup(*out);reinterpret_cast<PFN_vkDestroyDevice>(gdpa(*out,"vkDestroyDevice"))(*out,a);*out=VK_NULL_HANDLE;return VK_ERROR_OUT_OF_HOST_MEMORY;
 }
 return result;
}
}
extern "C" {
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL patchGDPA(VkDevice d,const char*n){
 if(!std::strcmp(n,"vkGetDeviceProcAddr"))return reinterpret_cast<PFN_vkVoidFunction>(patchGDPA);
 if(!std::strcmp(n,"vkDestroyDevice"))return reinterpret_cast<PFN_vkVoidFunction>(destroyDevice);
 auto next=d?deviceFor(d).gdpa(d,n):nullptr;
 if(next)if(auto hook=observationHook(n))return hook;
 return next;
}
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL patchGIPA(VkInstance h,const char*n){
 if(!std::strcmp(n,"vkGetInstanceProcAddr"))return reinterpret_cast<PFN_vkVoidFunction>(patchGIPA);
 if(!std::strcmp(n,"vkGetDeviceProcAddr"))return reinterpret_cast<PFN_vkVoidFunction>(patchGDPA);
 if(!std::strcmp(n,"vkDestroyDevice"))return reinterpret_cast<PFN_vkVoidFunction>(destroyDevice);
 if(!std::strcmp(n,"vkCreateInstance"))return reinterpret_cast<PFN_vkVoidFunction>(createInstance);
 if(!std::strcmp(n,"vkDestroyInstance"))return reinterpret_cast<PFN_vkVoidFunction>(destroyInstance);
 if(!std::strcmp(n,"vkCreateDevice"))return reinterpret_cast<PFN_vkVoidFunction>(createDevice);
 if(!h)return nullptr;
 Instance s;{std::lock_guard<std::mutex>lock(mutex);s=instances.at(key(h));}
 auto next=s.gipa(h,n);
 if(next)if(auto hook=observationHook(n))return hook;
 return next;
}
__attribute__((visibility("default"))) VKAPI_ATTR VkResult VKAPI_CALL vkNegotiateLoaderLayerInterfaceVersion(VkNegotiateLayerInterface*v){
 if(v->loaderLayerInterfaceVersion>2)v->loaderLayerInterfaceVersion=2;
 v->pfnGetInstanceProcAddr=patchGIPA;v->pfnGetDeviceProcAddr=patchGDPA;v->pfnGetPhysicalDeviceProcAddr=nullptr;return VK_SUCCESS;
}
}
