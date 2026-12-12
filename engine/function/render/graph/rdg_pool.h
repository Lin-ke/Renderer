#pragma once

#include "engine/configs.h"
#include "engine/function/render/rhi/rhi_structs.h"

#include <array>
#include <cstdint>
#include <optional>
#include <unordered_map>
#include <vector>

template <typename Resource>
struct RDGIdleResource {
    Resource resource;
    uint64_t released_frame;
};

class RDGBufferPool {
public:
    struct PooledBuffer {
        RHIBufferRef buffer;
        RHIResourceState state;
    };

    PooledBuffer allocate(const RHIBufferInfo& info);
    void release(const PooledBuffer& pooled_buffer);
    uint32_t pooled_size() const { return pooled_size_; }
    uint32_t allocated_size() const { return allocated_size_; }
    void clear();

private:
    friend class RDGResourcePool;

    struct Key {
        Key(const RHIBufferInfo& info) : memory_usage(info.memory_usage), type(info.type),
            creation_flag(info.creation_flag), stride(info.stride) {}

        MemoryUsage memory_usage;
        ResourceType type;
        BufferCreationFlags creation_flag;
        uint32_t stride;

        bool operator==(const Key&) const = default;
        struct Hash { size_t operator()(const Key& key) const; };
    };

    std::unordered_map<Key, std::vector<RDGIdleResource<PooledBuffer>>, Key::Hash> pooled_buffers_;
    uint64_t frame_id_ = 0;
    std::optional<uint64_t> completed_frame_id_ = 0;
    uint32_t pooled_size_ = 0;
    uint32_t allocated_size_ = 0;
};

class RDGTexturePool {
public:
    struct PooledTexture {
        RHITextureRef texture;
        RHIResourceState state;
    };

    PooledTexture allocate(const RHITextureInfo& info);
    void release(const PooledTexture& pooled_texture, const RHITextureInfo& requested_info);
    uint32_t pooled_size() const { return pooled_size_; }
    uint32_t allocated_size() const { return allocated_size_; }
    void clear();

private:
    friend class RDGResourcePool;

    struct Key {
        Key(const RHITextureInfo& info) : info(info) {}
        RHITextureInfo info;

        bool operator==(const Key&) const = default;
        struct Hash { size_t operator()(const Key& key) const; };
    };

    std::unordered_map<Key, std::vector<RDGIdleResource<PooledTexture>>, Key::Hash> pooled_textures_;
    uint64_t frame_id_ = 0;
    std::optional<uint64_t> completed_frame_id_ = 0;
    uint32_t pooled_size_ = 0;
    uint32_t allocated_size_ = 0;
};

class RDGTextureViewPool {
public:
    struct PooledTextureView {
        RHITextureViewRef texture_view;
    };

    PooledTextureView allocate(const RHITextureViewInfo& info);
    void release(const PooledTextureView& pooled_texture_view);
    uint32_t pooled_size() const { return pooled_size_; }
    uint32_t allocated_size() const { return allocated_size_; }
    void clear();

private:
    friend class RDGResourcePool;

    struct Key {
        Key(const RHITextureViewInfo& info) : texture(reinterpret_cast<uintptr_t>(info.texture.get())),
            format(info.format), view_type(info.view_type), subresource(info.subresource) {}

        uintptr_t texture;
        RHIFormat format;
        TextureViewType view_type;
        TextureSubresourceRange subresource;

        bool operator==(const Key&) const = default;
        struct Hash { size_t operator()(const Key& key) const; };
    };

    std::unordered_map<Key, std::vector<RDGIdleResource<PooledTextureView>>, Key::Hash> pooled_texture_views_;
    uint64_t frame_id_ = 0;
    uint32_t pooled_size_ = 0;
    uint32_t allocated_size_ = 0;
};

class RDGDescriptorSetPool {
public:
    struct PooledDescriptor {
        RHIDescriptorSetRef descriptor;
    };

    PooledDescriptor allocate(const RHIRootSignatureRef& root_signature, uint32_t set);
    void release(const PooledDescriptor& pooled_descriptor, const RHIRootSignatureRef& root_signature, uint32_t set);
    uint32_t pooled_size() const { return pooled_size_; }
    uint32_t allocated_size() const { return allocated_size_; }
    void clear();

private:
    friend class RDGResourcePool;

    struct Key {
        Key(const RHIRootSignatureInfo& info, uint32_t set) : entries(info.get_entries()), set(set) {}

        std::vector<ShaderResourceEntry> entries;
        uint32_t set;

        bool operator==(const Key&) const = default;
        struct Hash { size_t operator()(const Key& key) const; };
    };

    std::unordered_map<Key, std::vector<RDGIdleResource<PooledDescriptor>>, Key::Hash> pooled_descriptors_;
    uint64_t frame_id_ = 0;
    uint32_t pooled_size_ = 0;
    uint32_t allocated_size_ = 0;
};

class RDGResourcePool {
public:
    explicit RDGResourcePool(uint64_t idle_frames = 120) : idle_frames_(idle_frames) {}

    // The completion ID is inclusive and absent until a frame fence completes.
    void begin_frame(uint64_t frame_id, std::optional<uint64_t> completed_frame_id);
    void discard_texture_views(const RHITexture* texture);
    void clear();

    RDGBufferPool buffers;
    RDGTexturePool textures;
    RDGTextureViewPool texture_views;
    std::array<RDGDescriptorSetPool, FRAMES_IN_FLIGHT> descriptor_sets;

private:
    uint64_t idle_frames_;
};
