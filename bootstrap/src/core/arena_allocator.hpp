#pragma once

#include "types.hpp"
#include <memory>
#include <vector>

// only use for primitive types without destructors
// unless you want to placement new and manually call destructors
class ArenaAllocator {
  public:
    ArenaAllocator(usize blockSize = 1024 * 1024);

    ArenaAllocator(const ArenaAllocator& other) = delete;
    ArenaAllocator& operator=(const ArenaAllocator& other) = delete;
    ArenaAllocator(ArenaAllocator && other) noexcept = default;
    ArenaAllocator& operator=(ArenaAllocator && other) noexcept = default;

    void* malloc(usize size, usize alignment);

    // free all blocks
    void reset();
    usize retained_bytes() const noexcept {
        usize result = blocks.capacity() * sizeof(Block);
        for (const auto& block : blocks) result += block.capacity;
        return result;
    }

  private:
    struct Block {
        std::unique_ptr<u08[]> data;
        usize capacity;
        usize used;
    };

    void* allocate_from_block(Block& block, usize size, usize alignment) noexcept;

    std::vector<Block> blocks;
    usize current_block;
    usize block_size;
};
