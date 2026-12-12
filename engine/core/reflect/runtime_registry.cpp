#include "engine/core/reflect/runtime_registry.h"

#include <cereal/external/rapidjson/document.h>
#include <charconv>
#include <unordered_map>

namespace json = CEREAL_RAPIDJSON_NAMESPACE;

namespace {

using Roots = std::map<std::string, ReflectRef, std::less<>>;
using Cache = std::unordered_map<std::string, ReflectRef>;

std::string quote(std::string_view value) {
    return ReflectScheme::serialize(std::string(value));
}

void append(std::string& object, std::string_view key, std::string value) {
    if (object.size() > 1) object += ',';
    object += quote(key) + ':' + value;
}

std::string error(std::string_view message) {
    return "{\"error\":" + quote(message) + '}';
}

const PropertyInfo* find_property(const ReflectRef& ref, std::string_view name) {
    if (!ref.type) return nullptr;
    const auto props = ClassDB::get().get_all_properties(ref.type->class_name);
    for (auto it = props.rbegin(); it != props.rend(); ++it) {
        if ((*it)->name == name) return *it;
    }
    return nullptr;
}

bool can_read(const PropertyInfo& property, bool explicit_access) {
    return property.runtime_getter && property.meta.affinity != reflect::Affinity::DeviceThread &&
        property.meta.cost != reflect::Cost::GpuSync && (explicit_access || property.meta.cost == reflect::Cost::Cheap);
}

std::string summary(const ReflectRef& ref) {
    switch (ref.kind) {
    case ReflectRef::Kind::Null: return "null";
    case ReflectRef::Kind::Scalar: return ref.json;
    case ReflectRef::Kind::Object: return "{\"type\":" + quote(ref.type_name) + '}';
    case ReflectRef::Kind::Sequence:
        return "{\"type\":" + quote(ref.type_name) + ",\"size\":" + std::to_string(ref.length(ref.address)) + '}';
    case ReflectRef::Kind::Unsupported: return "{\"type\":" + quote(ref.type_name) + ",\"unsupported\":true}";
    }
    return "null";
}

std::string property_schema(const PropertyInfo& property) {
    const auto& meta = property.meta;
    std::string result = "{";
    append(result, "type", quote(property.type_name));
    append(result, "read_only", "true");
    append(result, "serializable", meta.serializable ? "true" : "false");
    append(result, "metric", meta.metric ? "true" : "false");
    append(result, "toggle", meta.toggle ? "true" : "false");
    append(result, "thread", quote(meta.affinity == reflect::Affinity::ThreadSafe ? "thread_safe" :
        meta.affinity == reflect::Affinity::DeviceThread ? "device" : "main"));
    append(result, "cost", quote(meta.cost == reflect::Cost::Expensive ? "expensive" :
        meta.cost == reflect::Cost::GpuSync ? "gpu_sync" : "cheap"));
    if (!meta.category.empty()) append(result, "category", quote(meta.category));
    if (!meta.unit.empty()) append(result, "unit", quote(meta.unit));
    if (!meta.description.empty()) append(result, "description", quote(meta.description));
    if (meta.has_range) append(result, "range", '[' + std::to_string(meta.range.min) + ',' + std::to_string(meta.range.max) + ']');
    return result;
}

std::string inspect(const ReflectRef& ref, bool schema) {
    if (ref.kind != ReflectRef::Kind::Object) return summary(ref);
    std::string properties = "{";
    for (const auto* property : ClassDB::get().get_all_properties(ref.type->class_name)) {
        if (schema) {
            auto info = property_schema(*property);
            if (can_read(*property, false)) append(info, "value", summary(property->runtime_getter(ref)));
            append(properties, property->name, info + '}');
        } else if (can_read(*property, false)) {
            append(properties, property->name, summary(property->runtime_getter(ref)));
        }
    }
    properties += '}';
    if (!schema) return properties;
    return "{\"type\":" + quote(ref.type_name) + ",\"properties\":" + properties + '}';
}

struct Resolved {
    ReflectRef ref;
    std::string error;
};

Resolved select_element(const ReflectRef& sequence, std::string_view selector) {
    if (sequence.kind != ReflectRef::Kind::Sequence) return {{}, "Selection requires an array"};
    const size_t length = sequence.length(sequence.address);
    size_t index = 0;
    const auto parsed = std::from_chars(selector.data(), selector.data() + selector.size(), index);
    if (parsed.ec == std::errc{} && parsed.ptr == selector.data() + selector.size()) {
        if (index >= length) return {{}, "Array index out of range"};
        return {sequence.element(sequence, index), {}};
    }
    // Type and field selectors are explicit requests. Bound the work done in
    // a single frame even when the scene contains very large containers.
    if (length > 10000) return {{}, "Array too large for a linear selector; use an index"};
    const auto equals = selector.find('=');
    for (size_t i = 0; i < length; ++i) {
        auto element = sequence.element(sequence, i);
        if (equals == std::string_view::npos) {
            if (element.type_name == selector) return {std::move(element), {}};
        } else {
            const auto* property = find_property(element, selector.substr(0, equals));
            if (!property || !can_read(*property, false)) continue;
            const auto value = property->runtime_getter(element);
            if (value.kind == ReflectRef::Kind::Scalar &&
                (value.json == quote(selector.substr(equals + 1)) || value.json == selector.substr(equals + 1)))
                return {std::move(element), {}};
        }
    }
    return {{}, "No matching array element"};
}

Resolved resolve(const Roots& roots, std::string_view path, Cache& cache) {
    const auto root_end = path.find_first_of(".[");
    const auto name = path.substr(0, root_end);
    const auto root = roots.find(name);
    if (root == roots.end()) return {{}, "Unknown root object"};
    ReflectRef current = root->second;
    size_t offset = name.size();
    size_t depth = 0;
    while (offset < path.size()) {
        if (++depth > 32) return {{}, "Path too deep"};
        if (path[offset] == '.') {
            const size_t start = ++offset;
            const auto end = path.find_first_of(".[", start);
            offset = end == std::string_view::npos ? path.size() : end;
            std::string prefix(path.substr(0, offset));
            if (const auto found = cache.find(prefix); found != cache.end()) {
                current = found->second;
                continue;
            }
            const auto* property = find_property(current, path.substr(start, offset - start));
            if (!property) return {{}, "Unknown property: " + std::string(path.substr(start, offset - start))};
            if (!can_read(*property, true)) return {{}, "Property requires an unsupported execution policy"};
            current = property->runtime_getter(current);
            cache.emplace(std::move(prefix), current);
        } else if (path[offset] == '[') {
            const auto end = path.find(']', offset + 1);
            if (end == std::string_view::npos || end == offset + 1) return {{}, "Invalid array selector"};
            auto element = select_element(current, path.substr(offset + 1, end - offset - 1));
            if (!element.error.empty()) return element;
            current = std::move(element.ref);
            offset = end + 1;
        } else {
            return {{}, "Invalid path"};
        }
    }
    return {std::move(current), {}};
}

void query(const ReflectRef& ref, const std::string& path, std::string_view tag,
           std::string_view category, unsigned depth, std::string& result) {
    if (!ref.type || depth == 0) return;
    for (const auto* property : ClassDB::get().get_all_properties(ref.type->class_name)) {
        if (!can_read(*property, false)) continue;
        const auto& meta = property->meta;
        const bool tag_match = tag.empty() || (tag == "Metric" && meta.metric) || (tag == "Toggle" && meta.toggle);
        const bool category_match = category.empty() || category == meta.category;
        const std::string property_path = path + '.' + property->name;
        const auto value = property->runtime_getter(ref);
        if (value.kind == ReflectRef::Kind::Object) {
            query(value, property_path, tag, category, depth - 1, result);
        } else if (tag_match && category_match) {
            auto entry = property_schema(*property);
            append(entry, "value", summary(value));
            append(result, property_path, entry + '}');
        }
    }
}

std::string_view field(const json::Value& object, const char* name) {
    const auto it = object.FindMember(name);
    return it != object.MemberEnd() && it->value.IsString() ?
        std::string_view(it->value.GetString(), it->value.GetStringLength()) : std::string_view{};
}

} // namespace

std::string RuntimeObjectRegistry::handle(std::string_view request, std::optional<uint64_t> sampled_frame_id) const {
    json::Document document;
    document.Parse(request.data(), request.size());
    if (document.HasParseError() || !document.IsObject()) return error("Invalid JSON request");
    const auto method = field(document, "method");
    const auto path = field(document, "path");
    Cache cache;
    std::string result = "{";
    if (method == "list") {
        for (const auto& [name, root] : roots_) append(result, name, quote(root.type_name));
        result += '}';
    } else if (method == "get") {
        const auto paths = document.FindMember("paths");
        if (paths == document.MemberEnd() || !paths->value.IsArray() || paths->value.Empty() || paths->value.Size() > 64)
            return error("get requires 1-64 paths");
        for (const auto& item : paths->value.GetArray()) {
            if (!item.IsString()) return error("Invalid path");
            const std::string_view item_path(item.GetString(), item.GetStringLength());
            const auto resolved = resolve(roots_, item_path, cache);
            append(result, item_path, resolved.error.empty() ? inspect(resolved.ref, false) : error(resolved.error));
        }
        result += '}';
    } else if (method == "inspect") {
        const auto resolved = resolve(roots_, path, cache);
        if (!resolved.error.empty()) return error(resolved.error);
        result = inspect(resolved.ref, true);
    } else if (method == "query") {
        const auto tag = field(document, "tag");
        const auto category = field(document, "category");
        if (!tag.empty() && tag != "Metric" && tag != "Toggle") return error("Unknown tag");
        if (path.empty()) {
            for (const auto& [name, root] : roots_) query(root, name, tag, category, 4, result);
        } else {
            const auto resolved = resolve(roots_, path, cache);
            if (!resolved.error.empty()) return error(resolved.error);
            query(resolved.ref, std::string(path), tag, category, 4, result);
        }
        result += '}';
    } else {
        return error("Unknown method");
    }
    return "{\"sampled_frame_id\":" + (sampled_frame_id ? std::to_string(*sampled_frame_id) : "null") +
        ",\"result\":" + result + '}';
}
