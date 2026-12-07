#pragma once
// SVR-003A: Room Setup exit.
//
// After Room Setup saves calibration, Valve.VR.InteractionSystem.Util.Quit
// calls Process.GetCurrentProcess().Kill(). The repair makes it call
// UnityEngine.Application.Quit() so Unity and OpenVR shut down normally.
//
// The method body and the three member references are resolved by name and
// signature from the assembly's own .NET metadata (ECMA-335); each must be
// unique, and the body must be exactly that call sequence. Anything else
// leaves Room Setup unchanged. install() repairs the loaded assembly inside
// the running Room Setup (from the patch layer); locate() finds the same bytes
// in the file, so the manager can restore an assembly that an earlier release
// edited on disk.

#include "code_patch.hpp"
#include "file_repair.hpp"
#include <cstring>
#include <dlfcn.h>
#include <fstream>
#include <iterator>
#include <link.h>
#include <string>
#include <vector>

namespace steamvrRoomSetup {

// The method body's file offset and RVA.
struct Method { uint64_t offset = 0, rva = 0; std::string stock, repaired; };

inline bool resolve(std::string_view pe, Method& out) {
    using namespace std::literals;
    const steamvrFile::Reader u{pe};
    if (u(0, 2) != 0x5a4d) return false;
    const auto header = u(0x3c, 4);
    if (u(header, 4) != 0x4550) return false;
    const auto sections = u(header + 6, 2), optional = header + 24, table = optional + u(header + 20, 2);
    const auto plus = u(optional, 2) == 0x20b;
    if (u(optional + (plus ? 108 : 92), 4) <= 14) return false;
    const auto offset = [&](uint64_t rva) -> uint64_t {
        for (uint64_t i = 0; i < sections && !u.bad; ++i) {
            const auto s = table + 40 * i, base = u(s + 12, 4);
            if (rva >= base && rva - base < u(s + 16, 4)) return u(s + 20, 4) + rva - base;
        }
        u.bad = true;
        return 0;
    };

    // CLI header -> metadata root -> #~, #Strings and #Blob streams.
    const auto cli = offset(u(optional + (plus ? 112 : 96) + 14 * 8, 4));
    const auto root = offset(u(cli + 8, 4));
    if (u.bad || u(root, 4) != 0x424a5342) return false;
    auto q = root + 16 + u(root + 12, 4);
    const auto streams = u(q + 2, 2);
    q += 4;
    uint64_t tables = 0, strings = 0, blobs = 0;
    for (uint64_t i = 0; i < streams && !u.bad; ++i) {
        const auto name = u.text(q + 8);
        const auto start = root + u(q, 4);
        if (name == "#~") tables = start;
        else if (name == "#Strings") strings = start;
        else if (name == "#Blob") blobs = start;
        else if (name == "#-") return false;  // Uncompressed tables are not supported.
        q += 8 + (name.size() + 4) / 4 * 4;
    }
    if (u.bad || !tables || !strings || !blobs) return false;

    // Row counts and column sizes for tables 0x00-0x0A (Module..MemberRef).
    const auto heaps = u(tables + 6, 1), valid = u(tables + 8, 8);
    uint64_t rows[64] = {};
    q = tables + 24;
    for (int t = 0; t < 64; ++t) if (valid >> t & 1) { rows[t] = u(q, 4); q += 4; }
    const size_t str = heaps & 1 ? 4 : 2, guid = heaps & 2 ? 4 : 2, blob = heaps & 4 ? 4 : 2;
    const auto index = [&](int t) -> size_t { return rows[t] < 0x10000 ? 2 : 4; };
    const auto coded = [&](std::initializer_list<int> targets, int bits) -> size_t {
        for (const int t : targets) if (rows[t] >= (1u << (16 - bits))) return 4;
        return 2;
    };
    const auto scope = coded({0x00, 0x1a, 0x23, 0x01}, 2), typeRef = coded({0x02, 0x01, 0x1b}, 2);
    const auto parent = coded({0x02, 0x01, 0x1a, 0x06, 0x1b}, 3);
    const std::vector<std::vector<size_t>> columns{
        {2, str, guid, guid, guid},                          // 0x00 Module
        {scope, str, str},                                   // 0x01 TypeRef
        {4, str, str, typeRef, index(0x04), index(0x06)},    // 0x02 TypeDef
        {index(0x04)},                                       // 0x03 FieldPtr
        {2, str, blob},                                      // 0x04 Field
        {index(0x06)},                                       // 0x05 MethodPtr
        {4, 2, 2, str, blob, index(0x08)},                   // 0x06 MethodDef
        {index(0x08)},                                       // 0x07 ParamPtr
        {2, 2, str},                                         // 0x08 Param
        {index(0x02), typeRef},                              // 0x09 InterfaceImpl
        {parent, str, blob},                                 // 0x0A MemberRef
    };
    uint64_t start[11], width[11];
    for (int t = 0; t < 11; ++t) {
        width[t] = 0;
        for (const auto c : columns[t]) width[t] += c;
        start[t] = q;
        q += rows[t] * width[t];
    }
    if (u.bad || !u.slice(tables, q - tables).size()) return false;
    // Column `c` of 1-based row `r` in table `t`.
    const auto cell = [&](int t, uint64_t r, size_t c) {
        auto at = start[t] + (r - 1) * width[t];
        for (size_t i = 0; i < c; ++i) at += columns[t][i];
        return u(at, columns[t][c]);
    };
    const auto name = [&](uint64_t i) { return u.text(strings + i); };
    const auto signature = [&](uint64_t i) {  // Blob with its compressed length prefix.
        const auto at = blobs + i, b = u(at, 1);
        const uint64_t prefix = b < 0x80 ? 1 : b < 0xc0 ? 2 : 4;
        const auto length = prefix == 1 ? b : prefix == 2 ? (b & 0x3f) << 8 | u(at + 1, 1)
                                                          : (b & 0x1f) << 24 | u(at + 1, 1) << 16 | u(at + 2, 1) << 8 | u(at + 3, 1);
        return u.slice(at + prefix, length);
    };
    // The unique 1-based row matching `match`, or 0.
    const auto unique = [&](int t, auto match) {
        uint64_t found = 0;
        for (uint64_t r = 1; r <= rows[t] && !u.bad; ++r) if (match(r)) { if (found) return uint64_t(0); found = r; }
        return u.bad ? uint64_t(0) : found;
    };
    const auto type = [&](std::string_view space, std::string_view typeName) {
        return unique(0x01, [&](uint64_t r) { return name(cell(0x01, r, 1)) == typeName && name(cell(0x01, r, 2)) == space; });
    };
    // A MemberRef of TypeRef `owner` (MemberRefParent tag 1), by name and signature prefix.
    const auto member = [&](uint64_t owner, std::string_view method, std::string_view sig) -> uint32_t {
        const auto r = owner ? unique(0x0a, [&](uint64_t r) {
            return cell(0x0a, r, 0) == (owner << 3 | 1) && name(cell(0x0a, r, 1)) == method &&
                   signature(cell(0x0a, r, 2)).substr(0, sig.size()) == sig;
        }) : 0;
        return r ? uint32_t(0x0a000000 | r) : 0;
    };
    // Signatures: static Process(); instance void(); static void().
    const auto process = type("System.Diagnostics", "Process");
    const auto current = member(process, "GetCurrentProcess", "\x00\x00\x12"sv);
    const auto kill = member(process, "Kill", "\x20\x00\x01"sv);
    const auto quit = member(type("UnityEngine", "Application"), "Quit", "\x00\x00\x01"sv);
    if (!current || !kill || !quit) return false;

    const auto util = unique(0x02, [&](uint64_t r) {
        return name(cell(0x02, r, 1)) == "Util" && name(cell(0x02, r, 2)) == "Valve.VR.InteractionSystem";
    });
    if (!util) return false;
    const auto first = cell(0x02, util, 5), last = util < rows[0x02] ? cell(0x02, util + 1, 5) : rows[0x06] + 1;
    uint64_t method = 0;
    for (auto r = first; r < last && !u.bad; ++r) {
        if (name(cell(0x06, r, 3)) != "Quit" || signature(cell(0x06, r, 4)) != "\x00\x00\x01"sv) continue;
        if (method) return false;
        method = r;
    }
    if (!method || u.bad) return false;

    // Tiny header (11 bytes of IL), then: call current; callvirt kill; ret.
    const auto token = [](uint32_t t) { return std::string{char(t), char(t >> 8), char(t >> 16), char(t >> 24)}; };
    out.rva = cell(0x06, method, 0);
    out.offset = offset(out.rva);
    out.stock = "\x2e\x28"s + token(current) + "\x6f" + token(kill) + "\x2a";
    out.repaired = "\x2e\x28"s + token(quit) + std::string(5, '\0') + "\x2a";
    const auto body = u.slice(out.offset, out.stock.size());
    return !u.bad && (body == out.stock || body == out.repaired);
}

inline steamvrFile::Spans locate(std::string_view pe) {
    Method m;
    if (!resolve(pe, m)) return {};
    return {{m.offset, m.stock, m.repaired}};
}

enum class Result { pending, applied, alreadyApplied, notFound, failed };

inline const char* describe(Result result) {
    switch (result) {
    case Result::pending: return "pending";
    case Result::applied: return "applied";
    case Result::alreadyApplied: return "already-applied";
    case Result::notFound: return "not-found (Quit changed or fixed; repair inactive)";
    case Result::failed: return "failed (Mono interface or memory write; repair inactive)";
    }
    return "unknown";
}

// Repairs the loaded Assembly-CSharp inside the running Room Setup, before
// Mono first compiles Util.Quit or a caller that could inline it. Returns
// pending until Mono has loaded the assembly. The callers are button handlers,
// which first run well after SteamVR's client creates its Vulkan instance,
// where this repair lands at the latest.
inline Result install() {
    // Unity's Mono runtime, whatever its build calls it (libmono.so, libmonobdwgc-2.0.so).
    std::vector<std::string> candidates;
    dl_iterate_phdr([](dl_phdr_info* info, size_t, void* out) {
        const std::string_view name(info->dlpi_name ? info->dlpi_name : "");
        if (name.substr(name.rfind('/') + 1).rfind("libmono", 0) == 0)
            static_cast<std::vector<std::string>*>(out)->emplace_back(name);
        return 0;
    }, &candidates);
    void* mono = nullptr;
    for (const auto& path : candidates) {
        mono = dlopen(path.c_str(), RTLD_LAZY | RTLD_NOLOAD);
        if (mono && dlsym(mono, "mono_assembly_foreach")) break;
        if (mono) dlclose(mono);
        mono = nullptr;
    }
    if (!mono) return Result::pending;
    struct Api {
        void (*foreach)(void (*)(void*, void*), void*);
        void* (*image)(void*);
        const char* (*name)(void*);
        const char* (*filename)(void*);
        char* (*map)(void*, uint32_t);
        void* found;
    } api{reinterpret_cast<decltype(Api::foreach)>(dlsym(mono, "mono_assembly_foreach")),
          reinterpret_cast<decltype(Api::image)>(dlsym(mono, "mono_assembly_get_image")),
          reinterpret_cast<decltype(Api::name)>(dlsym(mono, "mono_image_get_name")),
          reinterpret_cast<decltype(Api::filename)>(dlsym(mono, "mono_image_get_filename")),
          reinterpret_cast<decltype(Api::map)>(dlsym(mono, "mono_image_rva_map")), nullptr};
    dlclose(mono);  // Still loaded by Unity; this only drops our reference.
    if (!api.foreach || !api.image || !api.name || !api.filename || !api.map) return Result::failed;
    api.foreach([](void* assembly, void* data) {
        auto& a = *static_cast<Api*>(data);
        const auto image = assembly ? a.image(assembly) : nullptr;
        const char* name = image ? a.name(image) : nullptr;
        if (name && !std::strcmp(name, "Assembly-CSharp")) a.found = image;
    }, &api);
    if (!api.found) return Result::pending;

    const char* filename = api.filename(api.found);
    if (!filename) return Result::failed;
    std::ifstream file(filename, std::ios::binary);
    const std::string bytes((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    Method m;
    if (!resolve(bytes, m)) return Result::notFound;
    // The loaded image is what Mono compiles from; it must hold the same body.
    auto* body = api.map(api.found, uint32_t(m.rva));
    if (!body) return Result::failed;
    if (!std::memcmp(body, m.repaired.data(), m.repaired.size())) return Result::alreadyApplied;
    if (std::memcmp(body, m.stock.data(), m.stock.size())) return Result::notFound;
    // Image data in a private mapping or a heap copy; a write never reaches the file.
    return codePatch::write(body, m.repaired.data(), m.repaired.size()) ? Result::applied : Result::failed;
}

}  // namespace steamvrRoomSetup
