#pragma once
// SVR-013: Input high-water mark.
//
// SteamVR's client library (vrclient.so, loaded in every OpenVR game) sizes
// each frame's per-device input vector by a high-water mark that starts at
// twice the game's action count. When a frame overflows, the slack is added to
// the mark, and nothing ever lowers it. Input that piles up while the headset
// is in standby overflows the first frame after it wakes, so one burst can set
// the mark to a million entries; from then on every frame allocates and zeroes
// 32 bytes per entry on the game's main thread, and the game stutters until it
// restarts. The repair turns the store of the raised mark into a load of the
// same field: a burst costs its own frame once, and the mark keeps its
// starting value.
//
// The site is matched by its instructions and by the log message it reports,
// and must be unique. Anything else, including a fixed SteamVR, leaves the
// library unchanged.

#include "code_patch.hpp"
#include <cstring>
#include <link.h>
#include <string_view>

namespace inputHighWaterMark {

enum class Result { pending, applied, alreadyApplied, notFound, failed };

inline const char* describe(Result result) {
    switch (result) {
    case Result::pending: return "pending";
    case Result::applied: return "applied";
    case Result::alreadyApplied: return "already-applied";
    case Result::notFound: return "not-found (overflow handling changed or fixed; repair inactive)";
    case Result::failed: return "failed (memory write; repair inactive)";
    }
    return "unknown";
}

// Returns pending until vrclient.so is loaded.
inline Result install() {
#if defined(__x86_64__)
    // lea rsi,[rip+message]; sub rcx,rdx; mov edi,2; sar rcx,5;
    // add ecx,[r12+0x2b0]; mov [r12+0x2b0],ecx; mov rdx,[rax+0x50];
    // sub rdx,[rax+0x48]; xor eax,eax; sar rdx,5
    static constexpr std::string_view lea{"\x48\x8d\x35", 3};
    static constexpr std::string_view body{
        "\x48\x29\xd1\xbf\x02\x00\x00\x00\x48\xc1\xf9\x05\x41\x03\x8c\x24\xb0\x02\x00\x00"
        "\x41\x89\x8c\x24\xb0\x02\x00\x00\x48\x8b\x50\x50\x48\x2b\x50\x48\x31\xc0\x48\xc1\xfa\x05", 42};
    static constexpr std::string_view message{"[Input] Previous frame overflowed per-device vector by %u actions"};
    static constexpr size_t store = 21;  // 0x89 store; 0x8b is the repaired load.
    struct Search { bool loaded; int count; char* site; } search{false, 0, nullptr};

    dl_iterate_phdr([](dl_phdr_info* info, size_t, void* context) {
        const std::string_view name(info->dlpi_name ? info->dlpi_name : "");
        if (name.size() < 12 || name.substr(name.size() - 12) != "/vrclient.so") return 0;
        auto& s = *static_cast<Search*>(context);
        s.loaded = true;
        const auto readable = [info](uintptr_t at, size_t size) {
            for (unsigned i = 0; i < info->dlpi_phnum; ++i) {
                const auto& p = info->dlpi_phdr[i];
                const auto first = info->dlpi_addr + p.p_vaddr;
                if (p.p_type == PT_LOAD && (p.p_flags & PF_R) && at >= first && at + size <= first + p.p_filesz)
                    return true;
            }
            return false;
        };
        for (unsigned i = 0; i < info->dlpi_phnum; ++i) {
            const auto& segment = info->dlpi_phdr[i];
            if (segment.p_type != PT_LOAD || !(segment.p_flags & PF_X)) continue;
            auto* begin = reinterpret_cast<char*>(info->dlpi_addr + segment.p_vaddr);
            const std::string_view code(begin, segment.p_filesz);
            const auto head = body.substr(0, store);
            for (auto at = code.find(head); at != code.npos; at = code.find(head, at + 1)) {
                if (at < 7 || at + body.size() > code.size() || code.compare(at - 7, 3, lea)) continue;
                const auto stored = code[at + store];
                if ((stored != '\x89' && stored != '\x8b') ||
                    code.compare(at + store + 1, body.size() - store - 1, body.substr(store + 1))) continue;
                int32_t displacement;
                std::memcpy(&displacement, begin + at - 4, sizeof(displacement));
                const auto text = reinterpret_cast<uintptr_t>(begin + at) + displacement;
                if (!readable(text, message.size()) ||
                    std::memcmp(reinterpret_cast<const char*>(text), message.data(), message.size())) continue;
                ++s.count;
                s.site = begin + at + store;
            }
        }
        return 1;
    }, &search);

    if (!search.loaded) return Result::pending;
    if (search.count != 1) return Result::notFound;
    if (*search.site == '\x8b') return Result::alreadyApplied;
    // One byte: a thread running the site executes either instruction.
    constexpr char load = '\x8b';
    return codePatch::write(search.site, &load, 1) ? Result::applied : Result::failed;
#else
    return Result::notFound;
#endif
}

}  // namespace inputHighWaterMark
