#pragma once

#include "engine/core/reflect/class_db.h"
#include "engine/core/reflect/reflect_meta.h"
#include "engine/function/framework/component.h"
#include <array>
#include <optional>
#include <type_traits>

namespace reflect {

template <typename T> struct Indirect { static constexpr bool value = false; };
template <typename T> struct Indirect<T*> { static constexpr bool value = true; using Element = T; };
template <typename T, typename D> struct Indirect<std::unique_ptr<T, D>> { static constexpr bool value = true; using Element = T; };
template <typename T> struct Indirect<std::shared_ptr<T>> { static constexpr bool value = true; using Element = T; };
template <typename T> struct Indirect<std::optional<T>> { static constexpr bool value = true; using Element = T; };

template <typename T> struct Sequence { static constexpr bool value = false; };
template <typename T, typename A> struct Sequence<std::vector<T, A>> { static constexpr bool value = true; using Element = T; };
template <typename T, size_t N> struct Sequence<std::array<T, N>> { static constexpr bool value = true; using Element = T; };

template <typename T>
std::string type_name() {
    using U = std::remove_cvref_t<T>;
    if constexpr (Indirect<U>::value) return type_name<typename Indirect<U>::Element>();
    else if constexpr (Sequence<U>::value) return "array<" + type_name<typename Sequence<U>::Element>() + ">";
    else if constexpr (Reflected<U>) return std::string(Reflection<U>::name);
    else if constexpr (std::is_same_v<U, bool>) return "bool";
    else if constexpr (std::is_same_v<U, std::string> || std::is_same_v<U, std::string_view>) return "string";
    else if constexpr (std::is_same_v<U, float>) return "float";
    else if constexpr (std::is_same_v<U, double>) return "double";
    else if constexpr (std::is_integral_v<U>) return std::string(std::is_signed_v<U> ? "int" : "uint") + std::to_string(sizeof(U) * 8);
    else return typeid(U).name();
}

template <typename T>
ReflectRef ref(const T& value, std::shared_ptr<const void> owner = {}) {
    using U = std::remove_cvref_t<T>;
    if constexpr (Indirect<U>::value) {
        return value ? ref(*value, std::move(owner)) : ReflectRef{};
    } else if constexpr (Sequence<U>::value) {
        ReflectRef result;
        result.kind = ReflectRef::Kind::Sequence;
        result.address = std::addressof(value);
        result.owner = std::move(owner);
        result.type_name = type_name<U>();
        result.length = [](const void* address) {
            return static_cast<const U*>(address)->size();
        };
        result.element = [](const ReflectRef& sequence, size_t index) {
            const auto& elements = *static_cast<const U*>(sequence.address);
            if (index >= elements.size()) return ReflectRef{};
            return ref(elements[index], sequence.owner);
        };
        return result;
    } else if constexpr (std::is_base_of_v<Component, U>) {
        ReflectRef result;
        result.component = &value;
        result.address = dynamic_cast<const void*>(&value);
        result.type = ClassDB::get().get_class_info(value.get_component_type_name());
        result.kind = result.type ? ReflectRef::Kind::Object : ReflectRef::Kind::Unsupported;
        result.type_name = std::string(value.get_component_type_name());
        result.owner = std::move(owner);
        return result;
    } else if constexpr (std::is_arithmetic_v<U>) {
        return ReflectRef::scalar(ReflectScheme::serialize(value), type_name<U>());
    } else if constexpr (std::is_enum_v<U>) {
        return ref(static_cast<std::underlying_type_t<U>>(value));
    } else if constexpr (std::is_same_v<U, std::string> || std::is_same_v<U, std::string_view>) {
        return ReflectRef::scalar(ReflectScheme::serialize(std::string(value)), "string");
    } else {
        ReflectRef result;
        result.address = std::addressof(value);
        result.type = ClassDB::get().get_native_type(typeid(U));
        result.kind = result.type ? ReflectRef::Kind::Object : ReflectRef::Kind::Unsupported;
        result.type_name = result.type ? result.type->class_name : type_name<U>();
        result.owner = std::move(owner);
        return result;
    }
}

// Materialize getter results returned by value so nested accesses cannot
// outlive the temporary. References remain borrowed from the enclosing object.
template <typename T, typename Accessor>
ReflectRef read(const ReflectRef& object, Accessor accessor) {
    const T* instance = nullptr;
    if constexpr (std::is_base_of_v<Component, T>) {
        instance = dynamic_cast<const T*>(object.component);
    } else if (object.type && object.type->native_type == typeid(T)) {
        instance = static_cast<const T*>(object.address);
    }
    if (!instance) return {};
    using Result = std::invoke_result_t<Accessor, const T&>;
    if constexpr (std::is_reference_v<Result>) {
        return ref(std::invoke(accessor, *instance), object.owner);
    } else {
        auto storage = std::make_shared<std::remove_cvref_t<Result>>(std::invoke(accessor, *instance));
        return ref(*storage, storage);
    }
}

template <typename T>
void register_nested(ClassDB& db) {
    using U = std::remove_cvref_t<T>;
    if constexpr (Indirect<U>::value) register_nested<typename Indirect<U>::Element>(db);
    else if constexpr (Sequence<U>::value) register_nested<typename Sequence<U>::Element>(db);
    else if constexpr (Reflected<U>) db.register_type<U>();
}

} // namespace reflect

template <typename T>
const ClassInfo* ClassDB::register_type() {
    static_assert(reflect::Reflected<T>);
    if (const auto* existing = get_native_type(typeid(T))) return existing;

    const auto [entry, inserted] = classes_.try_emplace(std::string(reflect::Reflection<T>::name));
    if (!inserted) return nullptr;
    auto& info = entry->second;
    info.class_name = reflect::Reflection<T>::name;
    info.native_type = typeid(T);
    native_types_.emplace(typeid(T), &info);

    const auto add = [&](const auto& descriptor) {
        using Accessor = decltype(descriptor.accessor);
        using Field = std::invoke_result_t<Accessor, const T&>;
        reflect::register_nested<Field>(*this);
        PropertyInfo property;
        property.name = descriptor.name;
        property.type_name = reflect::type_name<Field>();
        property.type_index = typeid(std::remove_cvref_t<Field>);
        property.meta = descriptor.meta;
        property.runtime_getter = [accessor = descriptor.accessor](const ReflectRef& object) {
            return reflect::read<T>(object, accessor);
        };
        info.property_map.emplace(property.name, info.properties.size());
        info.properties.push_back(std::move(property));
    };
    std::apply([&](const auto&... properties) { (add(properties), ...); }, reflect::Reflection<T>::properties);
    return &info;
}
