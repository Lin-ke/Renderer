#pragma once

#include <string_view>

namespace reflect {

enum class Affinity { MainThread, ThreadSafe, DeviceThread };
enum class Cost { Cheap, Expensive, GpuSync };

struct Serializable {};
struct RuntimeOnly {};
struct ReadOnly {};
struct MainThread {};
struct ThreadSafe {};
struct DeviceThread {};
struct Cheap {};
struct Expensive {};
struct GpuSync {};
struct Metric {};
struct Toggle {};
struct Category { std::string_view value; };
struct Unit { std::string_view value; };
struct Desc { std::string_view value; };
struct Range { double min; double max; };

struct PropertyMeta {
    bool serializable = false;
    bool read_only = true;
    bool metric = false;
    bool toggle = false;
    Affinity affinity = Affinity::MainThread;
    Cost cost = Cost::Cheap;
    std::string_view category;
    std::string_view unit;
    std::string_view description;
    bool has_range = false;
    Range range{};
};

constexpr void apply_tag(PropertyMeta& meta, Serializable) { meta.serializable = true; }
constexpr void apply_tag(PropertyMeta& meta, RuntimeOnly) { meta.serializable = false; }
constexpr void apply_tag(PropertyMeta& meta, ReadOnly) { meta.read_only = true; }
constexpr void apply_tag(PropertyMeta& meta, MainThread) { meta.affinity = Affinity::MainThread; }
constexpr void apply_tag(PropertyMeta& meta, ThreadSafe) { meta.affinity = Affinity::ThreadSafe; }
constexpr void apply_tag(PropertyMeta& meta, DeviceThread) { meta.affinity = Affinity::DeviceThread; }
constexpr void apply_tag(PropertyMeta& meta, Cheap) { meta.cost = Cost::Cheap; }
constexpr void apply_tag(PropertyMeta& meta, Expensive) { meta.cost = Cost::Expensive; }
constexpr void apply_tag(PropertyMeta& meta, GpuSync) { meta.cost = Cost::GpuSync; }
constexpr void apply_tag(PropertyMeta& meta, Metric) { meta.metric = true; }
constexpr void apply_tag(PropertyMeta& meta, Toggle) { meta.toggle = true; }
constexpr void apply_tag(PropertyMeta& meta, Category tag) { meta.category = tag.value; }
constexpr void apply_tag(PropertyMeta& meta, Unit tag) { meta.unit = tag.value; }
constexpr void apply_tag(PropertyMeta& meta, Desc tag) { meta.description = tag.value; }
constexpr void apply_tag(PropertyMeta& meta, Range tag) { meta.has_range = true; meta.range = tag; }

template <typename... Tags>
constexpr PropertyMeta metadata(Tags... tags) {
    PropertyMeta meta;
    (apply_tag(meta, tags), ...);
    return meta;
}

} // namespace reflect
