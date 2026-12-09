#pragma once
// SVR-011: Steam VR overlay texture release.
//
// steamwebhelper (clienthandler_vr.cpp) frees a view's VR overlay texture
// record in two teardown loops, before re-creating it and in
// ReleaseVROverlayTexture, but never clears the view's pointer to it. The next
// release frees it again (glibc heap abort) and the next upload reads it
// (SIGSEGV), so the web helper crashes after a game exits in VR. Each matched
// site loads that pointer as the free's argument; the repair loads and clears
// it in one step, and the native code already skips or re-creates a null one.
//
// The layer installs it at the web helper's first Vulkan instance. Overlay
// textures exist only after SteamVR's client creates its instance, so no
// thread can be executing the sites while they are rewritten.

#include "code_patch.hpp"
#include <cstdio>
#include <link.h>
#include <string_view>

namespace overlayTextureRelease {

inline bool install() {
    static const bool installed = [] {
#if defined(__x86_64__)
        // The free's prologue, through its null check and context switch.
        constexpr std::string_view release{
            "\x55\x53\x48\x83\xec\x28\x64\x48\x8b\x04\x25\x28\x00\x00\x00\x48\x89\x44\x24\x18"
            "\x31\xc0\x48\x85\xf6\x74\x38\x48\x8b\x57\x08\x48\x89\xf3\x48\x89\xe5\x48\x8b\x37"
            "\x48\x89\xe7", 43};
        // mov rsi,[r13+0x580] or mov rsi,[rbx+0x580], then a call or (after
        // pop rbx) a tail jump into the free. Every count must match exactly.
        struct Site { std::string_view load, branch; int count; };
        constexpr Site sites[]{
            {{"\x49\x8b\xb5\x80\x05\x00\x00", 7}, {"\xe8", 1}, 2},
            {{"\x48\x8b\xb3\x80\x05\x00\x00", 7}, {"\xe8", 1}, 1},
            {{"\x48\x8b\xb3\x80\x05\x00\x00", 7}, {"\x5b\xe9", 2}, 1},
        };
        constexpr size_t total = 4;
        struct Search { std::string_view release; const Site* sites; char* found[total]; size_t count; } search{release, sites, {}, 0};

        dl_iterate_phdr([](dl_phdr_info* info, size_t, void* context) {
            if (info->dlpi_name && *info->dlpi_name) return 0;
            auto& match = *static_cast<Search*>(context);
            const char *begin = nullptr, *end = nullptr;
            for (unsigned i = 0; i < info->dlpi_phnum; ++i) {
                const auto& segment = info->dlpi_phdr[i];
                if (segment.p_type != PT_LOAD ||
                    (segment.p_flags & (PF_R | PF_W | PF_X)) != (PF_R | PF_X)) continue;
                if (begin) return 1;
                begin = reinterpret_cast<const char*>(info->dlpi_addr + segment.p_vaddr);
                end = begin + segment.p_filesz;
            }
            if (!begin) return 1;
            const std::string_view code(begin, end - begin);
            const auto body = code.find(match.release);
            if (body == code.npos || code.find(match.release, body + 1) != code.npos) return 1;
            for (size_t s = 0; s < 3; ++s) {
                const auto& site = match.sites[s];
                int count = 0;
                for (auto at = code.find(site.load); at != code.npos; at = code.find(site.load, at + 1)) {
                    const auto next = at + site.load.size();
                    if (next + site.branch.size() + 4 > code.size() ||
                        code.compare(next, site.branch.size(), site.branch)) continue;
                    int32_t displacement;
                    std::memcpy(&displacement, begin + next + site.branch.size(), sizeof(displacement));
                    if (next + site.branch.size() + 4 + displacement != body) continue;
                    if (++count > site.count) { match.count = 0; return 1; }
                    match.found[match.count++] = const_cast<char*>(begin + at);
                }
                if (count != site.count) { match.count = 0; return 1; }
            }
            return 1;
        }, &search);

        if (search.count != total) return false;
        auto* stubs = static_cast<unsigned char*>(codePatch::nearPage(reinterpret_cast<uintptr_t>(search.found[0])));
        if (!stubs) return false;
        // Every call site must reach the stubs with a 32-bit displacement.
        for (size_t i = 0; i < total; ++i) {
            const auto distance = int64_t(reinterpret_cast<uintptr_t>(stubs)) -
                                  int64_t(reinterpret_cast<uintptr_t>(search.found[i]) + 5);
            if (distance < INT32_MIN + 64 || distance > INT32_MAX - 64) { munmap(stubs, codePatch::pageSize()); return false; }
        }
        const auto page = codePatch::pageSize();

        // Per register: xor esi,esi; xchg rsi,[reg+0x580]; ret.
        for (size_t i = 0; i < 2; ++i) {
            auto* stub = stubs + 16 * i;
            stub[0] = 0x31; stub[1] = 0xf6;
            std::memcpy(stub + 2, sites[i].load.data(), 7);
            stub[3] = 0x87;
            stub[9] = 0xc3;
        }
        if (mprotect(stubs, page, PROT_READ | PROT_EXEC)) { munmap(stubs, page); return false; }

        // call stub; nop. On a failed write, earlier sites get their load back.
        size_t done = 0;
        for (; done < total; ++done) {
            auto* site = search.found[done];
            auto* stub = stubs + (site[0] == 0x49 ? 0 : 16);
            unsigned char call[7]{0xe8, 0, 0, 0, 0, 0x66, 0x90};
            const auto offset = static_cast<int32_t>(reinterpret_cast<uintptr_t>(stub) -
                                                   (reinterpret_cast<uintptr_t>(site) + 5));
            std::memcpy(call + 1, &offset, sizeof(offset));
            if (!codePatch::write(site, call, sizeof(call))) break;
        }
        if (done < total) {
            bool restored = true;
            while (done--) {
                const auto& load = sites[search.found[done][0] == 0x49 ? 0 : 1].load;
                restored &= codePatch::write(search.found[done], load.data(), load.size());
            }
            if (restored) munmap(stubs, page);  // Otherwise a site still calls it.
            return false;
        }
        std::fputs("STEAMWEBHELPER_OVERLAY_TEXTURE release guard installed\n", stderr);
        return true;
#else
        return false;
#endif
    }();
    return installed;
}

}  // namespace overlayTextureRelease
