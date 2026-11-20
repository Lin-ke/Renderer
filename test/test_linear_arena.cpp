#include "test/test_assertions.h"
#include "engine/core/memory/linear_arena.h"

TEST_CASE("Linear arena preserves aligned objects while growing and reuses pages", "[core][arena]") {
    struct alignas(128) Payload {
        uint64_t value;
    };

    memory::LinearArena arena(128);
    auto* first = arena.create<Payload>(17);
    auto* second = arena.create<Payload>(29);
    auto* large = arena.allocate(513, 256);
    REQUIRE(first);
    REQUIRE(second);
    REQUIRE(large);
    CHECK(reinterpret_cast<uintptr_t>(first) % alignof(Payload) == 0);
    CHECK(reinterpret_cast<uintptr_t>(second) % alignof(Payload) == 0);
    CHECK(reinterpret_cast<uintptr_t>(large) % 256 == 0);
    CHECK(first->value == 17);
    CHECK(second->value == 29);
    std::destroy_at(first);
    std::destroy_at(second);

    arena.reset();
    auto* reused = arena.create<Payload>(41);
    REQUIRE(reused);
    CHECK(reused == first);
    CHECK(reused->value == 41);
    CHECK(arena.allocate(513, 256) == large);
    std::destroy_at(reused);
}
