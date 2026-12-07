#pragma once
// SVR-012: PipeWire audio metadata.
//
// PipeWire reports property removal as a null value. vrserver's metadata
// callback forwards it to the audio default handler, which calls strstr on the
// value. The repair routes the entry through a guard in the padding after the
// function. Valid events resume at the original key check, with the original
// stack and call. The callback's unwind range grows to cover the guard; its
// last row already describes the caller's stack, and the guard never adjusts
// it.
//
// The callback is an exact, unique instruction match (only its call
// displacement may differ between builds); its unwind entry must have exactly
// the stock or repaired range. Anything else leaves vrserver unchanged.
// install() repairs the running vrserver (from the inert driver); locate()
// finds the same bytes in the file, so the manager can restore a vrserver that
// an earlier release edited on disk.

#include "code_patch.hpp"
#include "file_repair.hpp"
#include <cstring>
#include <link.h>

namespace steamvrPipewire {

inline constexpr std::string_view stockCallback{
    "\x85\xf6\x75\x1c\x48\x85\xd2\x48\x89\xd6\x74\x14\x55\x4c\x89\xc2"
    "\x48\x89\xe5\xe8\x00\x00\x00\x00\x31\xc0\x5d\xc3\x0f\x1f\x40\x00"
    "\x31\xc0\xc3\xcc\xcc\xcc\xcc\xcc\xcc\xcc\xcc\xcc\xcc\xcc", 46};
inline constexpr std::string_view repairedCallback{
    "\xeb\x21\x66\x90\x48\x85\xd2\x48\x89\xd6\x74\x14\x55\x4c\x89\xc2"
    "\x48\x89\xe5\xe8\x00\x00\x00\x00\x31\xc0\x5d\xc3\x0f\x1f\x40\x00"
    "\x31\xc0\xc3\x85\xf6\x75\xf9\x4d\x85\xc0\x74\xf4\xeb\xd6", 46};
inline constexpr size_t callDisplacement = 20;  // Zero above; kept from the code.
inline constexpr size_t entrySize = 4, guardOffset = 35;  // The only bytes that differ.
inline constexpr uint32_t stockRange = 0x23, repairedRange = 0x2e;

// Whether `code` at `i` is `pattern`, ignoring the call displacement.
// memcmp, not substr: the vrserver driver links no C++ runtime.
inline bool matches(std::string_view code, size_t i, std::string_view pattern) {
    const auto tail = callDisplacement + 4;
    return i + pattern.size() <= code.size() &&
           !std::memcmp(code.data() + i, pattern.data(), callDisplacement) &&
           !std::memcmp(code.data() + i + tail, pattern.data() + tail, pattern.size() - tail);
}
// Calls `found(i, repaired)` for each stock or repaired callback in `code`.
template <class Found> void find(std::string_view code, Found found) {
    for (const bool repaired : {false, true}) {
        const auto pattern = repaired ? repairedCallback : stockCallback;
        const std::string_view head(pattern.data(), callDisplacement);
        for (auto i = code.find(head); i != code.npos; i = code.find(head, i + 1))
            if (matches(code, i, pattern)) found(i, repaired);
    }
}

inline steamvrFile::Spans locate(std::string_view elf) {
    const steamvrFile::Reader r{elf};
    if (r.slice(0, 6) != std::string_view("\x7f" "ELF\x02\x01", 6) || r(0x3a, 2) != 64) return {};
    struct Section { std::string_view name; uint64_t type, flags, address, offset, size; };
    const auto table = r(0x28, 8), count = r(0x3c, 2);
    const auto names = r(table + 64 * r(0x3e, 2) + 24, 8);
    std::vector<Section> sections;
    for (uint64_t i = 0; i < count && !r.bad; ++i) {
        const auto h = table + 64 * i;
        sections.push_back({r.text(names + r(h, 4)), r(h + 4, 4), r(h + 8, 8), r(h + 16, 8), r(h + 24, 8), r(h + 32, 8)});
    }

    // The callback, stock or repaired, occurs exactly once in code.
    constexpr uint64_t executable = 4, noBits = 8;
    uint64_t at = 0, address = 0;
    int found = 0;
    for (const auto& s : sections) {
        if (!(s.flags & executable) || s.type == noBits) continue;
        find(r.slice(s.offset, s.size), [&](size_t i, bool) { at = s.offset + i; address = s.address + i; ++found; });
    }
    if (found != 1 || r.bad) return {};

    // Its FDE, with exactly the stock or repaired range, occurs exactly once.
    const Section* frames = nullptr;
    for (const auto& s : sections) if (s.name == ".eh_frame") frames = &s;
    if (!frames) return {};
    const auto skipLeb = [&](uint64_t& q) { while (r(q++, 1) & 0x80) {} };
    // The FDE pointer encoding from a CIE's augmentation, or -1.
    const auto encoding = [&](uint64_t cie) -> int {
        auto q = cie + 8;
        const auto version = r(q++, 1);
        const auto augmentation = r.text(q);
        q += augmentation.size() + 1;
        skipLeb(q), skipLeb(q);
        if (version == 1) ++q; else skipLeb(q);
        if (augmentation.empty()) return 0;
        if (augmentation[0] != 'z') return -1;
        skipLeb(q);
        for (const char c : augmentation.substr(1)) {
            if (c == 'R') return int(r(q, 1));
            if (c == 'L') { ++q; continue; }
            if (c != 'P') return -1;
            switch (r(q++, 1) & 0x0f) {
            case 0: case 4: case 0xc: q += 8; break;
            case 2: case 0xa: q += 2; break;
            case 3: case 0xb: q += 4; break;
            default: return -1;
            }
        }
        return 0;
    };
    uint64_t range = 0;
    found = 0;
    for (uint64_t p = frames->offset, end = p + frames->size; p + 8 <= end && !r.bad;) {
        const auto length = r(p, 4), id = r(p + 4, 4);
        if (!length || length == 0xffffffff) break;
        // Supported: 4-byte FDE pointers, absolute or PC-relative.
        if (const int e = id ? encoding(p + 4 - id) : -1; e >= 0 && (e & 0x07) == 3 && (e & 0xf0) <= 0x10) {
            auto begin = (e & 0x08) ? uint64_t(int64_t(int32_t(r(p + 8, 4)))) : r(p + 8, 4);
            if (e & 0x10) begin += frames->address + (p + 8 - frames->offset);
            const auto size = r(p + 12, 4);
            if (begin == address && (size == stockRange || size == repairedRange)) { range = p + 12; ++found; }
        }
        p += 4 + length;
    }
    if (found != 1 || r.bad) return {};
    const auto displacement = elf.substr(at + callDisplacement, 4);
    const auto withCall = [&](std::string_view pattern) {
        return std::string(pattern).replace(callDisplacement, 4, displacement);
    };
    const auto word = [](uint32_t value) { return std::string{char(value), 0, 0, 0}; };
    return {{at, withCall(stockCallback), withCall(repairedCallback)}, {range, word(stockRange), word(repairedRange)}};
}

enum class Result { applied, alreadyApplied, notFound, writeFailed };

inline const char* describe(Result result) {
    switch (result) {
    case Result::applied: return "applied";
    case Result::alreadyApplied: return "already-applied";
    case Result::notFound: return "not-found (handler changed or fixed; repair inactive)";
    case Result::writeFailed: return "write-failed (repair inactive)";
    }
    return "unknown";
}

// Repairs the running vrserver. Call before PipeWire events can arrive
// (driver load time). Uses only C library calls.
inline Result install() {
#if defined(__x86_64__)
    // The main executable: its one callback match and its unwind index.
    struct Scan {
        ElfW(Addr) base = 0;
        const ElfW(Phdr)* segments = nullptr;  // Mapped with the executable.
        ElfW(Half) segmentCount = 0;
        unsigned char* code = nullptr;
        bool repaired = false;
        int count = 0;
    } scan;
    dl_iterate_phdr([](dl_phdr_info* info, size_t, void* data) {
        auto& s = *static_cast<Scan*>(data);
        s.base = info->dlpi_addr, s.segments = info->dlpi_phdr, s.segmentCount = info->dlpi_phnum;
        for (unsigned i = 0; i < info->dlpi_phnum; ++i) {
            const auto& segment = info->dlpi_phdr[i];
            if (segment.p_type != PT_LOAD || !(segment.p_flags & PF_X)) continue;
            const std::string_view code(reinterpret_cast<const char*>(info->dlpi_addr + segment.p_vaddr), segment.p_filesz);
            find(code, [&](size_t at, bool repaired) {
                s.code = reinterpret_cast<unsigned char*>(info->dlpi_addr + segment.p_vaddr + at);
                s.repaired = repaired;
                ++s.count;
            });
        }
        return 1;  // The main executable only.
    }, &scan);
    if (scan.count != 1) return Result::notFound;

    // Whether [at, at + size) lies in one segment of type `type`.
    const auto inside = [&](const unsigned char* at, size_t size, uint32_t type) {
        const auto address = reinterpret_cast<uintptr_t>(at);
        for (unsigned i = 0; i < scan.segmentCount; ++i) {
            const auto& segment = scan.segments[i];
            const auto start = scan.base + segment.p_vaddr;
            if (segment.p_type == type && address >= start && size <= segment.p_filesz &&
                address - start <= segment.p_filesz - size) return true;
        }
        return false;
    };
    const unsigned char* h = nullptr;
    size_t indexSize = 0;
    for (unsigned i = 0; i < scan.segmentCount; ++i)
        if (scan.segments[i].p_type == PT_GNU_EH_FRAME) {
            h = reinterpret_cast<const unsigned char*>(scan.base + scan.segments[i].p_vaddr);
            indexSize = scan.segments[i].p_filesz;
        }

    // The FDE through .eh_frame_hdr's sorted table (version 1, the usual
    // encodings: PC-relative eh_frame pointer, udata4 count, datarel sdata4 pairs).
    const auto s32 = [](const unsigned char* p) { int32_t v; std::memcpy(&v, p, 4); return v; };
    if (!h || indexSize < 12 || h[0] != 1 || h[1] != 0x1b || h[2] != 0x03 || h[3] != 0x3b) return Result::notFound;
    const size_t entries = uint32_t(s32(h + 8));
    if (entries > (indexSize - 12) / 8) return Result::notFound;
    const auto target = reinterpret_cast<intptr_t>(scan.code) - reinterpret_cast<intptr_t>(h);
    const auto* table = h + 12;
    size_t low = 0, high = entries;
    unsigned char* fde = nullptr;
    while (low < high) {
        const auto mid = (low + high) / 2;
        const auto start = s32(table + 8 * mid);
        if (start == target) { fde = const_cast<unsigned char*>(h + s32(table + 8 * mid + 4)); break; }
        if (start < target) low = mid + 1; else high = mid;
    }
    // Its PC-relative 4-byte start must point back at the callback.
    if (!fde || !inside(fde, 16, PT_LOAD) || fde + 8 + s32(fde + 8) != scan.code) return Result::notFound;
    uint32_t range;
    std::memcpy(&range, fde + 12, 4);
    if (range != (scan.repaired ? repairedRange : stockRange)) return Result::notFound;
    if (scan.repaired) return Result::alreadyApplied;

    // Unwind range first, so the guard is covered before it is reachable; then
    // the guard in the padding; the entry last, as one store.
    const auto guardSize = repairedCallback.size() - guardOffset;
    if (!codePatch::write(fde + 12, &repairedRange, 4)) return Result::writeFailed;
    if (codePatch::write(scan.code + guardOffset, repairedCallback.data() + guardOffset, guardSize) &&
        codePatch::write(scan.code, repairedCallback.data(), entrySize)) return Result::applied;
    // Undo. Should a write fail here as well, what remains is unreachable
    // padding and an unwind range that also covers it: still correct.
    codePatch::write(scan.code + guardOffset, stockCallback.data() + guardOffset, guardSize);
    codePatch::write(fde + 12, &stockRange, 4);
    return Result::writeFailed;
#else
    return Result::notFound;
#endif
}

}  // namespace steamvrPipewire
