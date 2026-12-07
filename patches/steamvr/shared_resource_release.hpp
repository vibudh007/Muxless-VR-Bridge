#pragma once
// SVR-009: shared resource release.
//
// The compositor's shared-resource cleanup asks each resource for its type
// through a virtual call, even when the resource was already destroyed, and
// then crashes dispatching through the stale vtable. The repair replaces that
// call with a guard that validates the vtable first. Unknown types take the
// native "Unable to release resource of unknown type" path, which only logs.

#include "code_patch.hpp"
#include <atomic>
#include <cstdio>
#include <link.h>
#include <string_view>

namespace sharedResourceRelease {

#if defined(__x86_64__)
struct Range {
    uintptr_t begin{};
    uintptr_t end{};

    bool contains(uintptr_t address, size_t size) const {
        return address >= begin && address < end && size <= end - address;
    }
};

inline Range compositorCode;
inline Range compositorRelro;

inline int resourceType(const void* resource) {
    // All three Linux shared-resource classes have static vtables in the
    // compositor's RELRO segment. A freed object's first word can instead
    // hold glibc's free-list link. Validate before dereferencing that word.
    uintptr_t table;
    std::memcpy(&table, resource, sizeof(table));
    constexpr size_t typeSlot = 3 * sizeof(uintptr_t);
    if ((table % alignof(uintptr_t)) == 0 &&
        compositorRelro.contains(table, typeSlot + sizeof(uintptr_t))) {
        uintptr_t getter;
        std::memcpy(&getter, reinterpret_cast<const void*>(table + typeSlot), sizeof(getter));
        // A destroyed object's base vtable points at the C++ runtime's
        // pure-virtual handler, outside the compositor's code.
        if (compositorCode.contains(getter, 1)) {
            // The resource classes return their type as a constant: mov eax,imm32; ret.
            const auto* code = reinterpret_cast<const unsigned char*>(getter);
            if (compositorCode.contains(getter, 6) && code[0] == 0xb8 && code[5] == 0xc3) {
                int32_t type;
                std::memcpy(&type, code + 1, sizeof(type));
                return type;
            }
            return reinterpret_cast<int (*)(const void*)>(getter)(resource);
        }
    }

    static std::atomic_flag reported = ATOMIC_FLAG_INIT;
    if (!reported.test_and_set(std::memory_order_relaxed))
        std::fputs("STEAMVR_SHARED_RESOURCE prevented release through a stale vtable\n", stderr);
    // The verified native switch handles an unknown type without dereferencing
    // the resource. Its caller still clears the entry's other owned members.
    return 0;
}
#endif

inline bool install() {
    static const bool installed = [] {
#if defined(__x86_64__)
        // Match the native null checks, virtual call, and type switch. Its
        // unknown-type path must load the message below: a log, not an assert.
        // Match its owning entry cleanup separately; its call (displacement
        // zeroed below, differs between builds) must land on that body.
        constexpr std::string_view release{
            "\x55\x48\x89\xe5\x53\x48\x89\xfb\x48\x83\xec\x08"
            "\x48\x8b\x3f\x48\x85\xff\x74\x3c\x48\x83\x7b\x08\x00\x74\x35"
            "\x48\x8b\x07\xff\x50\x18\x83\xf8\x02\x74\x3a\x83\xf8\x03\x74\x75"
            "\x83\xf8\x01\x74\x50\x48\x8d\x3d", 51};
        constexpr std::string_view owner{
            "\x55\x48\x89\xe5\x53\x48\x89\xfb\x48\x8d\x7f\x10\x48\x83\xec\x08"
            "\xe8\x00\x00\x00\x00\x48\x8b\xb3\x80\x00\x00\x00"
            "\x48\x8d\x7b\x70", 32};
        static_assert(release.size() >= 33);
        constexpr std::string_view unknownType{"Unable to release resource of unknown type"};
        constexpr size_t callDisplacement = 17;
        constexpr size_t dispatchOffset = 27;
        constexpr size_t dispatchSize = 6;
        struct Search {
            std::string_view release, owner, unknownType;
            uintptr_t dispatch{};
        } search{release, owner, unknownType};

        dl_iterate_phdr([](dl_phdr_info* info, size_t, void* context) {
            if (info->dlpi_name && *info->dlpi_name) return 0;
            auto& match = *static_cast<Search*>(context);
            Range code;
            Range relro;
            const auto readable = [&](uintptr_t address, size_t size) {
                for (unsigned i = 0; i < info->dlpi_phnum; ++i) {
                    const auto& segment = info->dlpi_phdr[i];
                    const auto start = info->dlpi_addr + segment.p_vaddr;
                    if (segment.p_type == PT_LOAD && (segment.p_flags & PF_R) &&
                        Range{start, start + segment.p_filesz}.contains(address, size)) return true;
                }
                return false;
            };
            for (unsigned i = 0; i < info->dlpi_phnum; ++i) {
                const auto& segment = info->dlpi_phdr[i];
                const auto start = info->dlpi_addr + segment.p_vaddr;
                if (segment.p_type == PT_GNU_RELRO) relro = {start, start + segment.p_memsz};
                if (segment.p_type != PT_LOAD ||
                    (segment.p_flags & (PF_R | PF_W | PF_X)) != (PF_R | PF_X)) continue;
                if (code.begin) return 1;
                code = {start, start + segment.p_filesz};
            }
            if (!code.begin || !relro.begin) return 1;
            const auto* begin = reinterpret_cast<const char*>(code.begin);
            const auto* end = reinterpret_cast<const char*>(code.end);
            const std::string_view text(begin, end - begin);
            const auto body = text.find(match.release);
            if (body == text.npos || text.find(match.release, body + 1) != text.npos) return 1;
            const auto next = body + match.release.size() + 4;  // After lea rdi,[rip+message].
            if (next > text.size()) return 1;
            int32_t displacement;
            std::memcpy(&displacement, begin + next - 4, sizeof(displacement));
            const auto message = code.begin + next + displacement;
            if (!readable(message, match.unknownType.size()) ||
                std::memcmp(reinterpret_cast<const void*>(message), match.unknownType.data(), match.unknownType.size())) return 1;
            // The one owner cleanup that calls this body.
            const auto head = match.owner.substr(0, callDisplacement);
            const auto tail = match.owner.substr(callDisplacement + 4);
            const char* caller = nullptr;
            for (auto at = text.find(head); at != text.npos; at = text.find(head, at + 1)) {
                if (at + match.owner.size() > text.size() ||
                    text.substr(at + callDisplacement + 4, tail.size()) != tail) continue;
                int32_t displacement;
                std::memcpy(&displacement, begin + at + callDisplacement, sizeof(displacement));
                if (at + callDisplacement + 4 + displacement != body) continue;
                if (caller) return 1;
                caller = begin + at;
            }
            if (!caller) return 1;
            compositorCode = code;
            compositorRelro = relro;
            match.dispatch = reinterpret_cast<uintptr_t>(begin + body + dispatchOffset);
            return 1;
        }, &search);

        if (!search.dispatch) return false;
        // call relay; nop, where the relay jumps to the guard.
        void* relay = codePatch::nearPage(search.dispatch);
        if (!relay) return false;
        const auto page = codePatch::pageSize();
        const unsigned char jump[]{0xff, 0x25, 0, 0, 0, 0};
        const auto destination = reinterpret_cast<uintptr_t>(resourceType);
        std::memcpy(relay, jump, sizeof(jump));
        std::memcpy(static_cast<char*>(relay) + sizeof(jump), &destination, sizeof(destination));
        unsigned char replacement[dispatchSize]{0xe8, 0, 0, 0, 0, 0x90};
        const auto offset = static_cast<int32_t>(reinterpret_cast<uintptr_t>(relay) - (search.dispatch + 5));
        std::memcpy(replacement + 1, &offset, sizeof(offset));
        if (mprotect(relay, page, PROT_READ | PROT_EXEC) ||
            !codePatch::write(reinterpret_cast<void*>(search.dispatch), replacement, sizeof(replacement))) {
            munmap(relay, page);
            return false;
        }
        std::fputs("STEAMVR_SHARED_RESOURCE release guard installed\n", stderr);
        return true;
#else
        return false;
#endif
    }();
    return installed;
}

}  // namespace sharedResourceRelease
