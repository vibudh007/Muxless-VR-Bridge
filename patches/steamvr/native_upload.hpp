#pragma once
// SVR-006: recognized native buffer uploaders lack ring-full recovery.
// Intercept before it reserves memory; retain its original copy/barrier logic.
// Only process memory is patched, once before the first renderer is initialized.
#include <algorithm>
#include <atomic>
#include <string>
#include <string_view>
#include <cstring>
#include <link.h>
#include <memory>
#include <mutex>
#include <unordered_map>
#include "code_patch.hpp"
#include "transfer_ring.hpp"

namespace nativeUpload {
// The six register arguments the matched prologue reads. Any return value is
// passed through unchanged.
using Upload=uint64_t(*)(void*,VkBuffer,uint64_t,uint64_t,const void*,uint32_t);
inline std::atomic<Upload> original{nullptr};
// Read from the matched uploader before `original` is published: the
// renderer's {mapped, buffer, memory, used} tuple and the ring's size bound.
inline uintptr_t slotOffset=0;
inline uint64_t limit=0;
// Never destroyed: the detour can run while the process exits.
inline std::mutex&mutex=*new std::mutex;
inline auto&renderers=*new std::unordered_map<uintptr_t,std::weak_ptr<TransferRing>>;
inline uint64_t upload(void*renderer,VkBuffer dst,uint64_t offset,uint64_t size,const void*data,uint32_t usage){
 auto next=original.load(std::memory_order_acquire);
 // Ordinary uploads keep their original path with only a cursor/bounds check.
 // No registry lookup, allocation, syscall or mutex on the nonoverflow path.
 if(!size||(size<=65535&&size%4==0))return next(renderer,dst,offset,size,data,usage);
 uint64_t used;std::memcpy(&used,static_cast<unsigned char*>(renderer)+slotOffset+offsetof(TransferRing::Fields,used),sizeof(used));
 if(used<limit&&size<limit-used)return next(renderer,dst,offset,size,data,usage);
 std::shared_ptr<TransferRing>ring;
 {std::lock_guard<std::mutex>g(mutex);auto i=renderers.find(reinterpret_cast<uintptr_t>(renderer));if(i!=renderers.end())ring=i->second.lock();}
 if(!ring)return next(renderer,dst,offset,size,data,usage);
 // Scope restores the allocator before returning. Pending primary-ring reads
 // are never overwritten, rewound or waited upon here.
 // The native allocator rejects an individual reservation >= its capacity.
 // Split only such oversized uploads; preserve byte offsets and alignment.
 auto*source=static_cast<const unsigned char*>(data);uint64_t result=0;
 while(size){
  auto part=std::min(size,limit-4);
  {auto scope=ring->spill(reinterpret_cast<uintptr_t>(renderer)+slotOffset,part);
   result=next(renderer,dst,offset,part,source,usage);}
  size-=part;offset+=part;source+=part;
 }
 return result;
}
inline void jump(unsigned char*out,uintptr_t target){
 const unsigned char instruction[6]={0xff,0x25,0,0,0,0};std::memcpy(out,instruction,6);std::memcpy(out+6,&target,8);
}
inline bool installed(){return original.load(std::memory_order_acquire)!=nullptr;}

inline bool install(){
 static const bool ready=[](){
#if defined(__x86_64__)
  static constexpr std::string_view entryBytes{
   "\x55\x4d\x89\xc3\x48\x89\xe5\x41\x57\x45\x89\xcf\x41\x56",14};
  // Match the ABI and the allocator's use of its tuple before detouring:
  //   mov rdi,[rbx+used]; lea rax,[rdi+r12]; cmp rax,bound  (bound = size-1)
  //   add rdi,[rbx+mapped]; mov rsi,[rbx+buffer]; add [rbx+used],r12
  // The tuple's offset and bound come from these instructions; the other
  // offsets must agree with the tuple layout. The detour reads the tuple
  // through its first argument, so rbx must be that argument (mov rbx,rdi),
  // and the function must take no stack arguments (mov reg,[rbp+0x10]).
  static constexpr std::string_view cursorBound{"\x4a\x8d\x04\x27\x48\x3d",6};
  struct Match {uintptr_t entry=0,slot=0;uint64_t limit=0;} found;
  dl_iterate_phdr([](dl_phdr_info*info,size_t,void*raw){
   if(info->dlpi_name&&*info->dlpi_name)return 0;
   auto&result=*static_cast<Match*>(raw);
   const auto disp=[](const char*at){int32_t v;std::memcpy(&v,at,4);return v;};
   const auto instruction=[](const char*opcode,int32_t offset){std::string bytes(opcode,3);bytes.append(reinterpret_cast<const char*>(&offset),4);return bytes;};
   for(unsigned i=0;i<info->dlpi_phnum;++i){
    const auto&segment=info->dlpi_phdr[i];
    if(segment.p_type!=PT_LOAD||(segment.p_flags&(PF_X|PF_R))!=(PF_X|PF_R))continue;
    constexpr size_t inspectedBytes=0x1a0;
    const auto*start=reinterpret_cast<const char*>(info->dlpi_addr+segment.p_vaddr);
    if(segment.p_filesz<inspectedBytes)continue;
    const auto*end=start+segment.p_filesz;
    const char*match=start;
    while((match=std::search(match,end,entryBytes.begin(),entryBytes.end()))!=end){
     if(size_t(end-match)<inspectedBytes)break;
     const std::string_view body(match,inspectedBytes);
     auto bound=body.find(cursorBound);
     const auto stackArgument=[&]{for(size_t i=0;i+2<body.size();++i)if(body[i]=='\x8b'&&(body[i+1]&0xc7)==0x45&&body[i+2]>=0x10)return true;return false;};
     if(bound>=7&&bound+10<=body.size()&&body.substr(bound-7,3)=="\x48\x8b\xbb"&&body.find("\x48\x89\xfb")<bound&&!stackArgument()){
      const auto used=disp(match+bound-4),limit=disp(match+bound+6);
      const auto slot=used-int32_t(offsetof(TransferRing::Fields,used));
      auto address=body.find(instruction("\x48\x03\xbb",slot+int32_t(offsetof(TransferRing::Fields,mapped))));
      auto buffer=body.find(instruction("\x48\x8b\xb3",slot+int32_t(offsetof(TransferRing::Fields,buffer))));
      auto advance=body.find(instruction("\x4c\x01\xa3",used));
      if(slot>0&&limit>4&&address!=body.npos&&buffer!=body.npos&&advance!=body.npos&&
         bound<address&&address<buffer&&buffer<advance){
       if(result.entry){result={};return 1;}
       result={reinterpret_cast<uintptr_t>(match),uintptr_t(slot),uint64_t(limit)+1};
      }
     }
     ++match;
    }
   }
   return 1;
  },&found);
  if(!found.entry)return false;
  const auto entry=found.entry;slotOffset=found.slot;limit=found.limit;
  const auto page=codePatch::pageSize();
  // The original entry, then a jump past it: the trampoline the detour calls.
  auto*trampoline=static_cast<unsigned char*>(mmap(nullptr,page,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0));if(trampoline==MAP_FAILED)return false;
  std::memcpy(trampoline,entryBytes.data(),entryBytes.size());jump(trampoline+14,entry+14);
  if(mprotect(trampoline,page,PROT_READ|PROT_EXEC)){munmap(trampoline,page);return false;}
  original.store(reinterpret_cast<Upload>(trampoline),std::memory_order_release);
  unsigned char detour[14];jump(detour,reinterpret_cast<uintptr_t>(upload));
  if(!codePatch::write(reinterpret_cast<void*>(entry),detour,sizeof(detour))){
   original.store(nullptr,std::memory_order_release);munmap(trampoline,page);return false;
  }
  std::fprintf(stderr,"STEAMVR_RING native overflow spill installed; ring capacity unchanged\n");return true;
#else
  return false;
#endif
 }();return ready;
}
inline void track(uintptr_t slot,const std::shared_ptr<TransferRing>&ring){std::lock_guard<std::mutex>g(mutex);renderers[slot-slotOffset]=ring;}
inline void forget(const std::shared_ptr<TransferRing>&ring){std::lock_guard<std::mutex>g(mutex);for(auto i=renderers.begin();i!=renderers.end();)if(i->second.expired()||i->second.lock()==ring)i=renderers.erase(i);else ++i;}
}
