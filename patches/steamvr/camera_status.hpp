// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// SVR-010: camera status reply.
//
// vrserver answers IVRTrackedCamera::IsVideoStreamActive by passing two
// adjacent, uninitialized stack slots to the headset driver as the `paused`
// and `elapsed` out parameters, then copying both into the IPC reply even when
// the driver reports no active stream and leaves them unwritten. A stale
// `paused` byte that is not 0 or 1 makes the protobuf Boolean outgrow its
// one-byte size budget during serialization, and vrserver aborts with
// "CHECK failed: !coded_out.HadError()". Room View (recenter, Room Setup, the
// dashboard camera) triggers the query, so any driver that leaves the outputs
// untouched for an inactive camera can crash SteamVR.
//
// The repair rewrites that one handler in vrserver's memory. It clears both
// slots before the driver call and publishes only a canonical Boolean. It
// keeps the driver's return value, the elapsed bits, the reply presence bits,
// the stack frame and the successful dispatch result. No file is edited.
//
// Self-bypass: it acts only on an exact, unique match of the stock handler.
// When SteamVR changes or fixes the handler, nothing matches and the repair
// reports "not-found" and stays inert. It is not tied to a SteamVR version.
#include <cstdint>
#include <cstring>
#include <elf.h>
#include <link.h>
#include <string_view>
#include <sys/mman.h>
#include <unistd.h>

namespace steamvrCameraStatus {

inline constexpr std::string_view stock{
    "\x55\x48\x89\xe5\x53\x48\x89\xd3\x48\x8d\x75\xeb\x48\x83\xec\x18"
    "\x48\x8b\x7f\x18\x48\x8d\x55\xec\x48\x8b\x07\xff\x50\x38\xf3\x0f"
    "\x10\x45\xec\x83\x4b\x10\x07\x88\x43\x18\x0f\xb6\x45\xeb\xf3\x0f"
    "\x11\x43\x1c\x88\x43\x19\x48\x83\xc4\x18\xb8\x01\x00\x00\x00\x5b"
    "\x5d\xc3", 66};
// push rbp; mov rbp,rsp; push rbx; mov rbx,rdx; lea rsi,[rbp-0x15]
// sub rsp,0x18; and qword [rsi],0          ; clear paused + elapsed slots
// mov rdi,[rdi+0x18]; lea rdx,[rbp-0x14]; mov rax,[rdi]; call [rax+0x38]
// mov [rbx+0x18],al                        ; driver result, unchanged
// cmp byte [rbp-0x15],1; sete [rbx+0x19]   ; canonical paused Boolean
// mov edx,[rbp-0x14]; mov [rbx+0x1c],edx   ; elapsed bits, unchanged
// or dword [rbx+0x10],7; add rsp,0x18; xor eax,eax; inc eax; pop rbx; pop rbp; ret
inline constexpr std::string_view repaired{
    "\x55\x48\x89\xe5\x53\x48\x89\xd3\x48\x8d\x75\xeb\x48\x83\xec\x18"
    "\x48\x83\x26\x00\x48\x8b\x7f\x18\x48\x8d\x55\xec\x48\x8b\x07\xff"
    "\x50\x38\x88\x43\x18\x80\x7d\xeb\x01\x0f\x94\x43\x19\x8b\x55\xec"
    "\x89\x53\x1c\x83\x4b\x10\x07\x48\x83\xc4\x18\x31\xc0\xff\xc0\x5b"
    "\x5d\xc3", 66};
static_assert(stock.size() == repaired.size(), "The repair must replace the handler in place");

enum class Result { applied, alreadyApplied, notFound, ambiguous, protectFailed };

inline const char *describe(Result result) {
    switch (result) {
    case Result::applied: return "applied";
    case Result::alreadyApplied: return "already-applied";
    case Result::notFound: return "not-found (SteamVR handler changed or fixed; repair inactive)";
    case Result::ambiguous: return "ambiguous (several candidate handlers; repair inactive)";
    case Result::protectFailed: return "memory-protection-failed (repair inactive)";
    }
    return "unknown";
}

struct Match {
    unsigned char *at = nullptr;
    unsigned count = 0;
};
struct Scan {
    Match stock, repaired;
};

inline void find(std::string_view code, std::string_view signature, Match &match) {
    for (auto offset = code.find(signature); offset != std::string_view::npos; offset = code.find(signature, offset + 1)) {
        match.at = reinterpret_cast<unsigned char *>(const_cast<char *>(code.data())) + offset;
        ++match.count;
    }
}

// Scans the main executable's executable segments (the first loaded object).
inline Scan scanExecutable() {
    Scan scan;
    dl_iterate_phdr([](dl_phdr_info *info, size_t, void *data) {
        auto &result = *static_cast<Scan *>(data);
        for (ElfW(Half) i = 0; i < info->dlpi_phnum; ++i) {
            const auto &segment = info->dlpi_phdr[i];
            if (segment.p_type != PT_LOAD || !(segment.p_flags & PF_X)) continue;
            const std::string_view code(reinterpret_cast<const char *>(info->dlpi_addr + segment.p_vaddr), segment.p_memsz);
            find(code, stock, result.stock);
            find(code, repaired, result.repaired);
        }
        return 1;
    }, &scan);
    return scan;
}

// Call before any client can reach the camera IPC handler (driver load time).
inline Result install() {
    const auto scan = scanExecutable();
    if (scan.stock.count + scan.repaired.count > 1) return Result::ambiguous;
    if (scan.repaired.count) return Result::alreadyApplied;
    if (!scan.stock.count) return Result::notFound;
    const auto page = static_cast<uintptr_t>(sysconf(_SC_PAGESIZE));
    const auto target = reinterpret_cast<uintptr_t>(scan.stock.at);
    const auto first = target & ~(page - 1);
    const auto size = ((target + repaired.size() + page - 1) & ~(page - 1)) - first;
    auto *region = reinterpret_cast<void *>(first);
    // Stay executable while writing: other vrserver threads may run code on
    // these pages. Fall back to W^X only if the policy refuses RWX.
    const bool executable = !mprotect(region, size, PROT_READ | PROT_WRITE | PROT_EXEC);
    if (!executable && mprotect(region, size, PROT_READ | PROT_WRITE)) return Result::protectFailed;
    std::memcpy(scan.stock.at, repaired.data(), repaired.size());
    if (mprotect(region, size, PROT_READ | PROT_EXEC) && !executable) _exit(127); // Never leave code unexecutable.
    return Result::applied;
}

} // namespace steamvrCameraStatus
