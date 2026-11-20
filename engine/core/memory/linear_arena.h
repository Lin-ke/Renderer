#pragma once

#include "engine/core/memory/memory.h"

#include <memory>
#include <utility>
#include <vector>

namespace memory {

// Storage is local to one owner at a time. Object addresses remain stable until reset.
class LinearArena {
public:
    explicit LinearArena(size_t page_size = 64 * 1024, Category category = Category::General)
        : page_size_(page_size), category_(category) {}
    LinearArena(const LinearArena&) = delete;
    LinearArena& operator=(const LinearArena&) = delete;

    [[nodiscard]] void* allocate(size_t bytes, size_t alignment = alignof(std::max_align_t));

    template<class T, class... Args>
    [[nodiscard]] T* create(Args&&... args) {
        auto* storage = static_cast<T*>(allocate(sizeof(T), alignof(T)));
        return storage ? std::construct_at(storage, std::forward<Args>(args)...) : nullptr;
    }

    // Callers destroy live objects first. The backing pages are kept for the next batch.
    void reset() noexcept;

private:
    struct PageDeleter {
        void operator()(std::byte* data) const { memory::deallocate(data); }
    };
    struct Page {
        std::unique_ptr<std::byte, PageDeleter> data;
        size_t capacity;
    };

    size_t page_size_;
    Category category_;
    std::vector<Page> pages_;
    size_t page_index_ = 0;
    size_t offset_ = 0;
};

} // namespace memory
