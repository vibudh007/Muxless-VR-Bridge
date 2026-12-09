#pragma once
// Shared pieces for locating repair bytes in a SteamVR file. Each repair finds
// its bytes from the file's own structure, never from fixed offsets, so a
// SteamVR update either still matches exactly or is not recognized.
// The vrserver driver includes it for its declarations only; it never calls
// the parts that allocate.

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace steamvrFile {

// One in-place change. The file holds either `stock` or `repaired` there.
struct Span {
    size_t offset;
    std::string stock, repaired;
};
using Spans = std::vector<Span>;  // Empty: the file is not recognized.

// Bounds-checked reads. A read past the end yields 0 or an empty view and
// marks the reader bad; a locator rejects the file when it is.
struct Reader {
    std::string_view bytes;
    mutable bool bad = false;

    std::string_view slice(uint64_t offset, uint64_t size) const {
        if (offset > bytes.size() || size > bytes.size() - offset) { bad = true; return {}; }
        return bytes.substr(offset, size);
    }
    // Little-endian field.
    uint64_t operator()(uint64_t offset, size_t size) const {
        uint64_t value = 0;
        const auto field = slice(offset, size);
        for (size_t i = field.size(); i--;) value = value << 8 | static_cast<unsigned char>(field[i]);
        return value;
    }
    // NUL-terminated string.
    std::string_view text(uint64_t offset) const {
        const auto end = offset < bytes.size() ? bytes.find('\0', offset) : bytes.npos;
        if (end == bytes.npos) { bad = true; return {}; }
        return bytes.substr(offset, end - offset);
    }
};

}  // namespace steamvrFile
