#pragma once
// SVR-006: validated SteamVR staging-ring retirement. No game or bridge changes.
#include <vulkan/vulkan.h>
#include <sys/uio.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <cstddef>
#include <cstdio>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <algorithm>
#include <optional>
#include <utility>
#include <cstdlib>
#include <type_traits>

class TransferRing {
public:
 struct Fields {uintptr_t mapped;VkBuffer buffer;VkDeviceMemory memory;uint64_t used;};
 struct Buffer {VkDeviceSize size;VkBufferUsageFlags usage;VkDeviceMemory memory=VK_NULL_HANDLE;VkDeviceSize offset=0;};
 struct Command {bool ended=false,submitted=false;uint64_t serial=0;};
 struct Ring {uintptr_t slot;Fields identity;uint64_t capacity;pid_t owner=0;bool disabled=false;uint64_t lastEnd=UINT64_MAX,resets=0,lastSerial=0;std::unordered_map<VkCommandBuffer,Command> commands;};
 struct Completion {VkFence fence;uint64_t serial;};
 struct Driver {VkDevice device;PFN_vkGetDeviceProcAddr gdpa;VkPhysicalDeviceMemoryProperties memoryProperties{};};
 // A spill lives while any recording copies from it. The native uploader
 // records its copy before returning, so a spill no recording took is unused.
 struct Spill {VkBuffer buffer=VK_NULL_HANDLE;VkDeviceMemory memory=VK_NULL_HANDLE;void*mapped=nullptr;bool coherent=false;std::vector<VkCommandBuffer> commands;};
 struct SpillScope {
  TransferRing*owner;uintptr_t slot;Fields saved;VkBuffer buffer;
  SpillScope(TransferRing*o,uintptr_t s,Fields f,VkBuffer b):owner(o),slot(s),saved(f),buffer(b){}
  SpillScope(const SpillScope&)=delete;SpillScope&operator=(const SpillScope&)=delete;
  SpillScope(SpillScope&&o)noexcept:owner(std::exchange(o.owner,nullptr)),slot(o.slot),saved(o.saved),buffer(o.buffer){}
  ~SpillScope(){if(owner)owner->finishSpill(slot,saved,buffer);}
 };
 explicit TransferRing(Driver d):driver(d){
  const auto get=[&](auto&f,const char*name){f=reinterpret_cast<std::decay_t<decltype(f)>>(d.gdpa(d.device,name));};
  get(vk.createBuffer,"vkCreateBuffer");get(vk.destroyBuffer,"vkDestroyBuffer");get(vk.requirements,"vkGetBufferMemoryRequirements");
  get(vk.allocate,"vkAllocateMemory");get(vk.free,"vkFreeMemory");get(vk.bind,"vkBindBufferMemory");get(vk.map,"vkMapMemory");get(vk.unmap,"vkUnmapMemory");
  get(vk.flush,"vkFlushMappedMemoryRanges");get(vk.fenceStatus,"vkGetFenceStatus");get(vk.destroyFence,"vkDestroyFence");
 }
 static bool read(uintptr_t address,Fields&out){iovec a{&out,sizeof(out)},b{reinterpret_cast<void*>(address),sizeof(out)};return process_vm_readv(getpid(),&a,1,&b,1,0)==ssize_t(sizeof(out));}
 static bool writeCursor(uintptr_t address){uint64_t zero=0;iovec a{&zero,8},b{reinterpret_cast<void*>(address+offsetof(Fields,used)),8};return process_vm_writev(getpid(),&a,1,&b,1,0)==8;}
 // Candidates: transfer-source-only buffers. A ring is validated at mapping,
 // and its capacity is the buffer's own size.
 void created(VkBuffer b,const VkBufferCreateInfo&c){if(c.usage==VK_BUFFER_USAGE_TRANSFER_SRC_BIT){std::lock_guard<std::mutex>g(lock);buffers[b]={c.size,c.usage};}}
 void bound(VkBuffer b,VkDeviceMemory m,VkDeviceSize offset){std::lock_guard<std::mutex>g(lock);auto i=buffers.find(b);if(i!=buffers.end()){i->second.memory=m;i->second.offset=offset;}}
 bool mapped(VkDeviceMemory memory,VkDeviceSize offset,VkDeviceSize size,void**out){
  if(offset)return false;
  std::lock_guard<std::mutex>g(lock);
  for(auto&entry:buffers){auto&b=entry.second;if(b.memory!=memory||b.offset||(size!=VK_WHOLE_SIZE&&size<b.size))continue;
   // The mapping's destination must be the {mapped, buffer, memory, used} tuple.
   Fields f{};auto slot=reinterpret_cast<uintptr_t>(out);
   if(!read(slot,f)||f.mapped!=reinterpret_cast<uintptr_t>(*out)||f.buffer!=entry.first||f.memory!=memory||f.used>b.size)continue;
   if(rings.count(entry.first)){disable(rings.at(entry.first),"ring remapped");continue;}
   rings.emplace(entry.first,Ring{slot,f,b.size,0,false,UINT64_MAX,0,0,{}});
   std::fprintf(stderr,"STEAMVR_RING validated capacity=%llu buffer=%p cursor=%llu\n",(unsigned long long)b.size,(void*)entry.first,(unsigned long long)f.used);
   return true;
  }
  return false;
 }
 // The native buffer uploader has not reserved/copied this upload yet. On
 // overflow use a separate, exactly-sized staging allocation, not a larger ring.
 // Existing commands keep their original buffer; the native tuple is restored
 // before returning to SteamVR. Spill memory belongs to its command recording.
 std::optional<SpillScope> spill(uintptr_t slot,uint64_t size){
  std::lock_guard<std::mutex>g(lock);Fields f{};
  if(!read(slot,f)||!size||(size<=65535&&size%4==0))return {};
  auto ri=rings.find(f.buffer);if(ri==rings.end())return {};
  auto&r=ri->second;if(size>=r.capacity||f.used>=r.capacity||size<r.capacity-f.used||r.slot!=slot||r.identity.mapped!=f.mapped||r.identity.memory!=f.memory||!sameThread(r))return {};
  auto unavailable=[](const char*stage)->std::optional<SpillScope>{std::fprintf(stderr,"STEAMVR_RING overflow staging unavailable: %s\n",stage);return {};};
  Spill a{};VkBufferCreateInfo bc{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};bc.size=size;bc.usage=VK_BUFFER_USAGE_TRANSFER_SRC_BIT;bc.sharingMode=VK_SHARING_MODE_EXCLUSIVE;
  if(vk.createBuffer(driver.device,&bc,nullptr,&a.buffer)!=VK_SUCCESS)return unavailable("create buffer");
  VkMemoryRequirements req{};vk.requirements(driver.device,a.buffer,&req);
  uint32_t type=UINT32_MAX;
  for(uint32_t i=0;i<driver.memoryProperties.memoryTypeCount;++i)if((req.memoryTypeBits&(1u<<i))&&(driver.memoryProperties.memoryTypes[i].propertyFlags&VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)){
   type=i;if(driver.memoryProperties.memoryTypes[i].propertyFlags&VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)break;
  }
  if(type==UINT32_MAX){release(a);return unavailable("no host-visible memory type");}
  a.coherent=driver.memoryProperties.memoryTypes[type].propertyFlags&VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
  VkMemoryAllocateInfo allocation{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};allocation.allocationSize=req.size;allocation.memoryTypeIndex=type;
  if(vk.allocate(driver.device,&allocation,nullptr,&a.memory)!=VK_SUCCESS){release(a);return unavailable("allocate/bind/map memory");}
  if(vk.bind(driver.device,a.buffer,a.memory,0)!=VK_SUCCESS||vk.map(driver.device,a.memory,0,VK_WHOLE_SIZE,0,&a.mapped)!=VK_SUCCESS){release(a);return unavailable("allocate/bind/map memory");}
  try{spills.emplace(a.buffer,a);}catch(...){release(a);return unavailable("track allocation");}
  Fields replacement{reinterpret_cast<uintptr_t>(a.mapped),a.buffer,a.memory,0};
  if(!writeFields(slot,replacement)){if(!writeFields(slot,f))std::abort();spills.erase(a.buffer);release(a);return {};}
  ++spillCount;if(spillCount<=3||spillCount%128==0)std::fprintf(stderr,"STEAMVR_RING spill bytes=%llu count=%llu; primary capacity unchanged\n",(unsigned long long)size,(unsigned long long)spillCount);
  return std::optional<SpillScope>(std::in_place,this,slot,f,a.buffer);
 }
 void allocated(VkCommandPool pool,uint32_t count,const VkCommandBuffer*commands){std::lock_guard<std::mutex>g(lock);for(uint32_t i=0;i<count;++i)commandPools[commands[i]]=pool;}
 void discarded(uint32_t count,const VkCommandBuffer*commands,bool freed=false){std::lock_guard<std::mutex>g(lock);for(uint32_t i=0;i<count;++i){discard(commands[i]);if(freed)commandPools.erase(commands[i]);}}
 void poolReset(VkCommandPool pool,bool destroyed){std::lock_guard<std::mutex>g(lock);for(auto i=commandPools.begin();i!=commandPools.end();){if(i->second==pool){discard(i->first);if(destroyed){i=commandPools.erase(i);continue;}}++i;}}
 void destroyed(VkBuffer b){std::lock_guard<std::mutex>g(lock);rings.erase(b);buffers.erase(b);}
 void unmapped(VkDeviceMemory m){std::lock_guard<std::mutex>g(lock);for(auto&entry:rings)if(entry.second.identity.memory==m)disable(entry.second,"mapping released");}
 void copy(VkCommandBuffer c,VkBuffer b,uint64_t end){
  std::lock_guard<std::mutex>g(lock);auto spill=spills.find(b);if(spill!=spills.end()){auto&users=spill->second.commands;if(std::find(users.begin(),users.end(),c)==users.end())users.push_back(c);return;}auto i=rings.find(b);if(i==rings.end())return;auto&r=i->second;
  if(r.disabled||!sameThread(r))return;
  auto&command=r.commands[c];if(command.ended||command.submitted){disable(r,"copy outside fresh recording");return;}
  if(reusable.count(c)){disable(r,"upload recorded for resubmission");return;}
  if(end!=UINT64_MAX&&end>r.capacity){disable(r,"copy exceeds allocation");return;}r.lastEnd=end;
 }
 void ended(VkCommandBuffer c){std::lock_guard<std::mutex>g(lock);for(auto&entry:rings){auto i=entry.second.commands.find(c);if(i!=entry.second.commands.end())i->second.ended=true;}}
 // A recording without ONE_TIME_SUBMIT may be submitted again after its fence,
 // so its upload bytes could never be retired safely; such an upload disables
 // the repair visibly instead.
 void begin(VkCommandBuffer c,VkCommandBufferUsageFlags flags){std::lock_guard<std::mutex>g(lock);recycle();discard(c);if(!(flags&VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT))reusable.insert(c);}
 // Called before downstream submit, never changes caller's fence or semaphore lists.
 bool touches(uint32_t count,const VkSubmitInfo*infos){std::lock_guard<std::mutex>g(lock);recycle();bool touched=false;for(auto&entry:rings){auto&r=entry.second;if(r.disabled)continue;for(uint32_t i=0;i<count;i++)for(uint32_t j=0;j<infos[i].commandBufferCount;j++){auto c=r.commands.find(infos[i].pCommandBuffers[j]);if(c!=r.commands.end()){if(!c->second.ended||c->second.submitted)disable(r,"upload resubmission or incomplete recording");else touched=true;}}}return touched;}
 void submitted(VkQueue q,uint32_t count,const VkSubmitInfo*infos,VkFence completion){
  std::lock_guard<std::mutex>g(lock);uint64_t serial=++submittedSerial;
  completions.push_back({completion,serial});
  for(auto&entry:rings){auto&r=entry.second;if(r.disabled)continue;for(uint32_t i=0;i<count;i++)for(uint32_t j=0;j<infos[i].commandBufferCount;j++){
   auto c=r.commands.find(infos[i].pCommandBuffers[j]);if(c==r.commands.end())continue;
   if(!sameThread(r))break;
   if(queue&&queue!=q){disable(r,"upload queue changed");break;}
   queue=q;r.owner=tid();c->second.submitted=true;c->second.serial=serial;r.lastSerial=serial;
  }}
 }
 void failed(){std::lock_guard<std::mutex>g(lock);for(auto&entry:rings)disable(entry.second,"submission or completion fence failed");}
 void unsupported(){std::lock_guard<std::mutex>g(lock);for(auto&entry:rings)disable(entry.second,"unsupported command submission or secondary recording");}
 // DestroyDevice implies the application has completed all device work.
 void cleanup(){std::lock_guard<std::mutex>g(lock);for(auto&entry:spills)release(entry.second);spills.clear();commandPools.clear();for(auto&c:completions)vk.destroyFence(driver.device,c.fence,nullptr);completions.clear();}
private:
 Driver driver;
 struct {PFN_vkCreateBuffer createBuffer;PFN_vkDestroyBuffer destroyBuffer;PFN_vkGetBufferMemoryRequirements requirements;PFN_vkAllocateMemory allocate;PFN_vkFreeMemory free;
  PFN_vkBindBufferMemory bind;PFN_vkMapMemory map;PFN_vkUnmapMemory unmap;PFN_vkFlushMappedMemoryRanges flush;PFN_vkGetFenceStatus fenceStatus;PFN_vkDestroyFence destroyFence;} vk{};
 std::mutex lock;std::unordered_map<VkBuffer,Spill>spills;std::unordered_map<VkCommandBuffer,VkCommandPool>commandPools;uint64_t spillCount=0;
 static bool writeFields(uintptr_t address,const Fields&f){iovec a{const_cast<Fields*>(&f),sizeof(f)},b{reinterpret_cast<void*>(address),sizeof(f)};return process_vm_writev(getpid(),&a,1,&b,1,0)==ssize_t(sizeof(f));}
 void release(Spill&a){if(a.mapped)vk.unmap(driver.device,a.memory);if(a.buffer)vk.destroyBuffer(driver.device,a.buffer,nullptr);if(a.memory)vk.free(driver.device,a.memory,nullptr);}
 void discard(VkCommandBuffer c){reusable.erase(c);for(auto&entry:rings)entry.second.commands.erase(c);for(auto i=spills.begin();i!=spills.end();){auto&users=i->second.commands;auto user=std::find(users.begin(),users.end(),c);
  if(user!=users.end()){users.erase(user);if(users.empty()){release(i->second);i=spills.erase(i);continue;}}++i;}}
 void finishSpill(uintptr_t slot,const Fields&saved,VkBuffer buffer){
  std::lock_guard<std::mutex>g(lock);auto i=spills.find(buffer);
  // Restore before any subsequent native upload can observe the temporary tuple.
  if(!writeFields(slot,saved)){std::fprintf(stderr,"STEAMVR_RING spill restoration failed\n");std::abort();}
  if(i==spills.end())return;
  auto&a=i->second;
  if(!a.coherent){VkMappedMemoryRange range{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};range.memory=a.memory;range.size=VK_WHOLE_SIZE;if(vk.flush(driver.device,1,&range)!=VK_SUCCESS)std::fprintf(stderr,"STEAMVR_RING spill flush failed\n");}
  if(a.commands.empty()){release(a);spills.erase(i);}
 }
 std::unordered_map<VkBuffer,Buffer>buffers;std::unordered_map<VkBuffer,Ring>rings;std::unordered_set<VkCommandBuffer>reusable;std::vector<Completion>completions;uint64_t submittedSerial=0,completedSerial=0;VkQueue queue=VK_NULL_HANDLE;
 static pid_t tid(){return static_cast<pid_t>(syscall(SYS_gettid));}
 static void disable(Ring&r,const char*why){if(!r.disabled)std::fprintf(stderr,"STEAMVR_RING inactive reason=%s\n",why);r.disabled=true;}
 static bool sameThread(Ring&r){if(r.owner&&r.owner!=tid()){disable(r,"upload author changed");return false;}return true;}
 void recycle(){
  // Poll only. No QueueWaitIdle/DeviceWaitIdle, no waits on future CPU work.
  size_t done=0;for(auto&c:completions){auto result=vk.fenceStatus(driver.device,c.fence);if(result==VK_NOT_READY)break;if(result!=VK_SUCCESS){for(auto&entry:rings)disable(entry.second,"completion status failed");break;}completedSerial=c.serial;vk.destroyFence(driver.device,c.fence,nullptr);done++;}
  if(done)completions.erase(completions.begin(),completions.begin()+done);
  for(auto&entry:rings){auto&r=entry.second;if(r.disabled||!r.owner||r.lastEnd==UINT64_MAX||r.owner!=tid()||r.lastSerial>completedSerial)continue;
   bool complete=std::all_of(r.commands.begin(),r.commands.end(),[&](const auto&e){return e.second.submitted&&e.second.serial<=completedSerial;});if(!complete)continue;
   Fields f{};if(!read(r.slot,f)||f.mapped!=r.identity.mapped||f.buffer!=r.identity.buffer||f.memory!=r.identity.memory||f.used>r.capacity){disable(r,"allocator identity changed");continue;}
   // Unknown image-layout sizes and partially reserved uploads never authorize reuse.
   if(!f.used||f.used!=r.lastEnd)continue;
   if(!writeCursor(r.slot)){disable(r,"cursor write failed");continue;}
   r.lastEnd=UINT64_MAX;r.resets++;
   if(r.resets<=3||r.resets%128==0)std::fprintf(stderr,"STEAMVR_RING retired bytes=%llu cycles=%llu\n",(unsigned long long)f.used,(unsigned long long)r.resets);
  }
 }
};
static_assert(sizeof(TransferRing::Fields)==32&&offsetof(TransferRing::Fields,used)==24);
