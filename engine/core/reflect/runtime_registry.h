#pragma once

#include "engine/core/reflect/runtime_reflect.h"
#include <map>

// Bound objects are owned by the engine. All evaluation runs on its owner
// thread; bindings are cleared before subsystem destruction.
class RuntimeObjectRegistry {
public:
    template <typename T>
    void bind(std::string name, const T* object) {
        if (!object) return;
        if (!ClassDB::get().register_type<T>()) return;
        roots_.insert_or_assign(std::move(name), reflect::ref(*object));
    }

    std::string handle(std::string_view request, std::optional<uint64_t> sampled_frame_id) const;

private:
    std::map<std::string, ReflectRef, std::less<>> roots_;
};
