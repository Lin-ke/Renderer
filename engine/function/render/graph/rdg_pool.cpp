#include "engine/function/render/graph/rdg_pool.h"
#include "engine/core/hash/murmur_hash.h"
#include "engine/core/utils/profile_probe.h"
#include "engine/function/render/rhi/rhi_resource.h"
#include "engine/main/engine_context.h"

#include <algorithm>
#include <initializer_list>
#include <unordered_set>
#include <utility>

namespace {
size_t hash_fields(std::initializer_list<uint64_t> fields, size_t seed = 0) {
    return MurmurHash64A(fields.begin(), static_cast<int>(fields.size() * sizeof(uint64_t)), seed);
}

bool reusable(MemoryUsage usage, uint64_t released_frame, std::optional<uint64_t> completed_frame_id) {
    // GPU-only resources can be reused in graphics queue order. CPU-visible memory
    // may be accessed during command preparation, ahead of previous GPU work.
    return usage == MEMORY_USAGE_GPU_ONLY || (completed_frame_id && released_frame <= *completed_frame_id);
}

RHITextureInfo normalize_texture_info(RHITextureInfo info) {
    if (!info.mip_levels) info.mip_levels = info.extent.mip_size();
    return info;
}

template <typename Buckets, typename ShouldEvict>
uint32_t evict_entries(Buckets& buckets, ShouldEvict should_evict) {
    uint32_t count = 0;
    for (auto bucket = buckets.begin(); bucket != buckets.end();) {
        const auto removed = std::erase_if(bucket->second, [&](const auto& entry) {
            return should_evict(bucket->first, entry);
        });
        count += static_cast<uint32_t>(removed);
        if (bucket->second.empty()) bucket = buckets.erase(bucket);
        else ++bucket;
    }
    return count;
}
}

size_t RDGBufferPool::Key::Hash::operator()(const Key& key) const {
    return hash_fields({key.memory_usage, key.type, key.creation_flag, key.stride});
}

size_t RDGTexturePool::Key::Hash::operator()(const Key& key) const {
    const auto& info = key.info;
    return hash_fields({info.format, info.extent.width, info.extent.height, info.extent.depth,
        info.array_layers, info.mip_levels, info.memory_usage, info.type, info.creation_flag});
}

size_t RDGTextureViewPool::Key::Hash::operator()(const Key& key) const {
    const auto& range = key.subresource;
    return hash_fields({key.texture, key.format, key.view_type, range.aspect, range.base_mip_level,
        range.level_count, range.base_array_layer, range.layer_count});
}

size_t RDGDescriptorSetPool::Key::Hash::operator()(const Key& key) const {
    size_t hash = key.set;
    for (const auto& entry : key.entries)
        hash = hash_fields({entry.set, entry.binding, entry.size, entry.frequency, entry.type}, hash);
    return hash;
}

RDGBufferPool::PooledBuffer RDGBufferPool::allocate(const RHIBufferInfo& info) {
    const auto backend = EngineContext::rhi();
    auto& buffers = pooled_buffers_[info];
    const auto available = std::find_if(buffers.begin(), buffers.end(), [&](const auto& entry) {
        return entry.resource.buffer->get_info().size >= info.size &&
            reusable(info.memory_usage, entry.released_frame, completed_frame_id_);
    });
    if (available != buffers.end()) {
        auto pooled = std::move(available->resource);
        if (available != buffers.end() - 1) *available = std::move(buffers.back());
        buffers.pop_back();
        --pooled_size_;
        backend->set_memory_cached(pooled.buffer, false);
        return pooled;
    }

    ProfileCaptureScope capture("RDGBufferPoolMiss");
    auto buffer = backend->create_buffer(info);
    if (buffer) ++allocated_size_;
    return {std::move(buffer), RESOURCE_STATE_UNDEFINED};
}

void RDGBufferPool::release(const PooledBuffer& pooled_buffer) {
    if (!pooled_buffer.buffer) return;
    EngineContext::rhi()->set_memory_cached(pooled_buffer.buffer, true);
    pooled_buffers_[pooled_buffer.buffer->get_info()].push_back({pooled_buffer, frame_id_});
    ++pooled_size_;
}

RDGTexturePool::PooledTexture RDGTexturePool::allocate(const RHITextureInfo& info) {
    const auto backend = EngineContext::rhi();
    const auto actual_info = normalize_texture_info(info);

    auto& textures = pooled_textures_[actual_info];
    const auto available = std::find_if(textures.begin(), textures.end(), [&](const auto& entry) {
        return reusable(info.memory_usage, entry.released_frame, completed_frame_id_);
    });
    if (available != textures.end()) {
        auto pooled = std::move(available->resource);
        if (available != textures.end() - 1) *available = std::move(textures.back());
        textures.pop_back();
        --pooled_size_;
        backend->set_memory_cached(pooled.texture, false);
        return pooled;
    }

    ProfileCaptureScope capture("RDGTexturePoolMiss");
    auto texture = backend->create_texture(actual_info);
    if (texture) ++allocated_size_;
    return {std::move(texture), RESOURCE_STATE_UNDEFINED};
}

void RDGTexturePool::release(const PooledTexture& pooled_texture, const RHITextureInfo& requested_info) {
    if (!pooled_texture.texture) return;
    EngineContext::rhi()->set_memory_cached(pooled_texture.texture, true);
    pooled_textures_[normalize_texture_info(requested_info)].push_back({pooled_texture, frame_id_});
    ++pooled_size_;
}

RDGTextureViewPool::PooledTextureView RDGTextureViewPool::allocate(const RHITextureViewInfo& info) {
    if (!info.texture) return {};
    auto actual_info = info;
    if (actual_info.format == FORMAT_UKNOWN) actual_info.format = info.texture->get_info().format;
    auto& range = actual_info.subresource;
    const auto& defaults = actual_info.texture->get_default_subresource_range();
    if (range.aspect == TEXTURE_ASPECT_NONE) range.aspect = defaults.aspect;
    if (!range.level_count) range.level_count = defaults.level_count - range.base_mip_level;
    if (!range.layer_count) range.layer_count = defaults.layer_count - range.base_array_layer;

    auto& views = pooled_texture_views_[actual_info];
    if (!views.empty()) {
        auto pooled = std::move(views.back().resource);
        views.pop_back();
        --pooled_size_;
        return pooled;
    }

    auto view = EngineContext::rhi()->create_texture_view(actual_info);
    if (view) ++allocated_size_;
    return {std::move(view)};
}

void RDGTextureViewPool::release(const PooledTextureView& pooled_texture_view) {
    if (!pooled_texture_view.texture_view) return;
    pooled_texture_views_[pooled_texture_view.texture_view->get_info()].push_back({pooled_texture_view, frame_id_});
    ++pooled_size_;
}

RDGDescriptorSetPool::PooledDescriptor RDGDescriptorSetPool::allocate(const RHIRootSignatureRef& root_signature, uint32_t set) {
    auto& descriptors = pooled_descriptors_[{root_signature->get_info(), set}];
    if (!descriptors.empty()) {
        auto pooled = std::move(descriptors.back().resource);
        descriptors.pop_back();
        --pooled_size_;
        return pooled;
    }

    auto descriptor = root_signature->create_descriptor_set(set);
    if (descriptor) ++allocated_size_;
    return {std::move(descriptor)};
}

void RDGDescriptorSetPool::release(const PooledDescriptor& pooled_descriptor,
    const RHIRootSignatureRef& root_signature, uint32_t set) {
    if (!pooled_descriptor.descriptor) return;
    // Recorded binds own their descriptor snapshots. An idle set must not pin resources.
    pooled_descriptor.descriptor->clear();
    pooled_descriptors_[{root_signature->get_info(), set}].push_back({pooled_descriptor, frame_id_});
    ++pooled_size_;
}

void RDGBufferPool::clear() {
    if (auto backend = EngineContext::rhi()) {
        for (const auto& [key, entries] : pooled_buffers_)
            for (const auto& entry : entries) backend->set_memory_cached(entry.resource.buffer, false);
    }
    pooled_buffers_.clear();
    pooled_size_ = 0;
}

void RDGTexturePool::clear() {
    if (auto backend = EngineContext::rhi()) {
        for (const auto& [key, entries] : pooled_textures_)
            for (const auto& entry : entries) backend->set_memory_cached(entry.resource.texture, false);
    }
    pooled_textures_.clear();
    pooled_size_ = 0;
}

void RDGTextureViewPool::clear() {
    pooled_texture_views_.clear();
    pooled_size_ = 0;
}

void RDGDescriptorSetPool::clear() {
    pooled_descriptors_.clear();
    pooled_size_ = 0;
}

void RDGResourcePool::begin_frame(uint64_t frame_id, std::optional<uint64_t> completed_frame_id) {
    buffers.frame_id_ = frame_id;
    buffers.completed_frame_id_ = completed_frame_id;
    textures.frame_id_ = frame_id;
    textures.completed_frame_id_ = completed_frame_id;
    texture_views.frame_id_ = frame_id;
    for (auto& descriptors : descriptor_sets) descriptors.frame_id_ = frame_id;
    if (!completed_frame_id || frame_id < idle_frames_) return;

    const auto last_expired_frame = std::min(frame_id - idle_frames_, *completed_frame_id);
    const auto backend = EngineContext::rhi();
    buffers.pooled_size_ -= evict_entries(buffers.pooled_buffers_, [&](const auto&, const auto& entry) {
        if (entry.released_frame > last_expired_frame) return false;
        backend->set_memory_cached(entry.resource.buffer, false);
        return true;
    });

    std::unordered_set<uintptr_t> evicted_textures;
    textures.pooled_size_ -= evict_entries(textures.pooled_textures_, [&](const auto&, const auto& entry) {
        if (entry.released_frame > last_expired_frame) return false;
        backend->set_memory_cached(entry.resource.texture, false);
        evicted_textures.insert(reinterpret_cast<uintptr_t>(entry.resource.texture.get()));
        return true;
    });
    texture_views.pooled_size_ -= evict_entries(texture_views.pooled_texture_views_, [&](const auto& key, const auto& entry) {
        return entry.released_frame <= last_expired_frame || evicted_textures.contains(key.texture);
    });

    for (auto& descriptors : descriptor_sets) {
        descriptors.pooled_size_ -= evict_entries(descriptors.pooled_descriptors_, [&](const auto&, const auto& entry) {
            return entry.released_frame <= last_expired_frame;
        });
    }
}

void RDGResourcePool::discard_texture_views(const RHITexture* texture) {
    const auto texture_key = reinterpret_cast<uintptr_t>(texture);
    std::erase_if(texture_views.pooled_texture_views_, [&](const auto& bucket) {
        if (bucket.first.texture != texture_key) return false;
        texture_views.pooled_size_ -= static_cast<uint32_t>(bucket.second.size());
        return true;
    });
}

void RDGResourcePool::clear() {
    for (auto& descriptors : descriptor_sets) descriptors.clear();
    texture_views.clear();
    textures.clear();
    buffers.clear();
}
