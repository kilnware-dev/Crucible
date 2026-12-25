#include "arena_allocator.hpp"

#include <cstdint>
#include <limits>
#include <new>
#include <stdexcept>

ArenaAllocator::ArenaAllocator(usize blockSize) : current_block(0), block_size(blockSize == 0 ? 1 : blockSize) {}

void* ArenaAllocator::allocate_from_block(Block& block, usize size, usize alignment) noexcept {
    if (block.used > block.capacity) {
        return nullptr;
    }

    const std::uintptr_t address = reinterpret_cast<std::uintptr_t>(block.data.get() + block.used);
    const usize padding = (alignment - (address & (alignment - 1))) & (alignment - 1);
    if (padding > block.capacity - block.used || size > block.capacity - block.used - padding) {
        return nullptr;
    }

    const usize start = block.used + padding;
    block.used = start + size;
    return block.data.get() + start;
}

void* ArenaAllocator::malloc(usize size, usize alignment) {
    if (alignment == 0 || (alignment & (alignment - 1)) != 0) {
        throw std::invalid_argument("arena allocation alignment must be a power of two");
    }

    const usize allocation_size = size == 0 ? 1 : size;
    for (usize index = current_block; index < blocks.size(); ++index) {
        if (void* allocation = allocate_from_block(blocks[index], allocation_size, alignment)) {
            current_block = index;
            return allocation;
        }
    }

    if (allocation_size > std::numeric_limits<usize>::max() - (alignment - 1)) {
        throw std::bad_alloc();
    }
    const usize required_capacity = allocation_size + alignment - 1;
    const usize capacity = required_capacity > block_size ? required_capacity : block_size;
    blocks.push_back(Block{std::make_unique<u08[]>(capacity), capacity, 0});
    current_block = blocks.size() - 1;

    void* allocation = allocate_from_block(blocks.back(), allocation_size, alignment);
    if (allocation == nullptr) {
        blocks.pop_back();
        throw std::bad_alloc();
    }
    return allocation;
}

void ArenaAllocator::reset() {
    blocks.clear();
    current_block = 0;
}
