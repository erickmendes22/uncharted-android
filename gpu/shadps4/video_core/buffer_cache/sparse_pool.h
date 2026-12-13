#pragma once
#include <cstdint>
namespace EldenSparse {
struct Plan { std::uint64_t allocate, offset; bool pooled; };
struct Pool {
    std::uint64_t capacity=0, used=0;
    constexpr Plan Reserve(std::uint64_t blocks, std::uint64_t block_bytes) {
        constexpr std::uint64_t Chunk=4ull*1024*1024, Small=256ull*1024;
        if (!blocks || !block_bytes || block_bytes>Small || blocks>Small/block_bytes)
            return {blocks,0,false};
        if (capacity-used<blocks) {
            capacity=Chunk/block_bytes; used=blocks;
            return {capacity,0,true};
        }
        const auto offset=used; used+=blocks;
        return {0,offset,true};
    }
};
constexpr std::uint64_t MemoryByteOffset(std::uint64_t offset_blocks,
                                         std::uint64_t relative_blocks,
                                         std::uint32_t shift) {
    return (offset_blocks+relative_blocks)<<shift;
}
}
