#include "engine/core/memory/linear_arena.h"

#include <algorithm>
#include <bit>

namespace memory {

void* LinearArena::allocate(size_t bytes, size_t alignment) {
    if (!bytes || !std::has_single_bit(alignment)) return nullptr;

    for (size_t index = page_index_; index < pages_.size(); ++index) {
        auto& page = pages_[index];
        const size_t start = index == page_index_ ? offset_ : 0;
        size_t remaining = page.capacity - start;
        void* storage = page.data.get() + start;
        if (std::align(alignment, bytes, storage, remaining)) {
            page_index_ = index;
            offset_ = page.capacity - remaining + bytes;
            return storage;
        }
    }

    const size_t capacity = std::max(page_size_, bytes);
    auto* storage = static_cast<std::byte*>(memory::allocate(capacity,
        std::max(alignment, alignof(std::max_align_t)), category_));
    if (!storage) return nullptr;

    pages_.push_back({std::unique_ptr<std::byte, PageDeleter>(storage), capacity});
    page_index_ = pages_.size() - 1;
    offset_ = bytes;
    return storage;
}

void LinearArena::reset() noexcept {
    page_index_ = 0;
    offset_ = 0;
}

} // namespace memory
