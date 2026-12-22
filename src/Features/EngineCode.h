#pragma once

#include <cstddef>
#include <cstdint>
#include <windows.h>

// A function of the game's is replaced only if it is, byte for byte, the code
// its replacement was written against. Its bytes name what it calls and reads
// by distance, so they are the same wherever the game is loaded.
namespace EngineCode {
    inline std::uint64_t Hash(const BYTE* bytes, const std::size_t count) {
        std::uint64_t hash = 0xCBF29CE484222325ull;
        for (std::size_t index = 0; index < count; ++index)
            hash = (hash ^ bytes[index]) * 0x100000001B3ull;
        return hash;
    }
} // namespace EngineCode
