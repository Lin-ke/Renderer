#pragma once

#include "engine/core/reflect/reflect_tags.h"
#include <tuple>

namespace reflect {

template <typename T>
struct Reflection;

template <typename T>
concept Reflected = requires { Reflection<T>::name; Reflection<T>::properties; };

template <typename Accessor>
struct PropertyDescriptor {
    std::string_view name;
    Accessor accessor;
    PropertyMeta meta;
};

template <typename T, typename Field, typename... Tags>
constexpr auto prop(std::string_view name, Field T::* member, Tags... tags) {
    return PropertyDescriptor<Field T::*>{ name, member, metadata(tags...) };
}

template <typename Accessor, typename... Tags>
constexpr auto readonly(std::string_view name, Accessor accessor, Tags... tags) {
    return PropertyDescriptor<Accessor>{ name, accessor, metadata(tags..., ReadOnly{}) };
}

} // namespace reflect
