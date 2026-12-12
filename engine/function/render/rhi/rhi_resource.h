#pragma once

#include "engine/function/render/rhi/rhi_structs.h"
#include <atomic>
#include <memory>
#include <mutex>
#include <optional>
#include <queue>
#include <span>
#include <vector>

class RHICommandList;
using RHICommandListRef = std::shared_ptr<RHICommandList>;

class RHIResource : public std::enable_shared_from_this<RHIResource> {
public:
    RHIResource() = delete;
    RHIResource(RHIResourceType resource_type) : resource_type_(resource_type){};
    virtual ~RHIResource(){};

    inline RHIResourceType get_type() { return resource_type_; }

    virtual void* raw_handle() { return nullptr; };

    virtual void destroy(){}; // Called when destroyed

    inline const std::string& get_name() const { return name_; }
    inline void set_name(const std::string& name) { name_ = name; }

private:
    RHIResourceType resource_type_;
    std::string name_ = "";
    uint32_t last_use_tick_ = 0; // Last used frame

    friend class RHIBackend;
};

// Basic Resources

struct RHIAsyncComputeSubmission {
    RHICommandContextRef graphics;
    RHICommandContextRef compute;
    RHICommandContextRef parallel_graphics;
};

class RHIQueue : public RHIResource {
public:
    RHIQueue(const RHIQueueInfo& info) : RHIResource(RHI_QUEUE), info_(info) {}

    virtual void wait_idle() = 0;
    virtual bool submit(std::span<const RHICommandContextRef> contexts, RHIFenceRef fence) = 0;
    virtual bool submit_async(std::span<const RHIAsyncComputeSubmission>, RHIFenceRef) { return false; }
    QueueType type() const { return info_.type; }

protected:
    RHIQueueInfo info_;
};

class RHISurface : public RHIResource {
public:
    RHISurface() : RHIResource(RHI_SURFACE){};

    inline Extent2D get_extent() const { return extent_; }

protected:
    Extent2D extent_;
};

class RHISwapchain : public RHIResource {
public:
    RHISwapchain(const RHISwapchainInfo& info) : RHIResource(RHI_SWAPCHAIN), info_(info) {}

    virtual uint32_t get_current_frame_index() = 0;
    virtual RHITextureRef get_texture(uint32_t index) = 0;
    virtual RHITextureRef get_new_frame(RHIFenceRef fence, RHISemaphoreRef signal_semaphore) = 0;
    virtual void present(RHISemaphoreRef wait_semaphore) = 0;
    
    Extent2D get_extent() const { return info_.extent; }

protected:
    RHISwapchainInfo info_;
};

class RHICommandPool : public RHIResource {
public:
    RHICommandPool(const RHICommandPoolInfo& info) : RHIResource(RHI_COMMAND_POOL), info_(info) {}

    virtual RHICommandListRef create_command_list(bool bypass = true);
    const RHIQueueRef& queue() const { return info_.queue; }

    void return_to_pool(RHICommandContextRef command_context) {
        std::lock_guard<std::mutex> lock(mutex_);
        idle_contexts_.push(command_context);
    }

protected:
    RHICommandPoolInfo info_;

    std::queue<RHICommandContextRef> idle_contexts_ = {};
    std::vector<RHICommandContextRef> contexts_ = {};
    std::mutex mutex_;

    friend class RHICommandList;
};

// Buffers, Textures, Shaders, Acceleration Structures

class RHIBuffer : public RHIResource {
public:
    RHIBuffer(const RHIBufferInfo& info) : RHIResource(RHI_BUFFER), info_(info) {}

    virtual bool init() { return true; }

    virtual void* map() = 0;
    virtual void unmap() = 0;
    // The caller changed only this byte range of the mapped buffer.
    virtual void unmap_written_range(uint64_t, uint64_t) { unmap(); }
    virtual std::vector<uint8_t> snapshot_data() const { return {}; }
    // A range can keep its own size and stride while sharing a native buffer.
    virtual RHIBufferRef get_backing_buffer() const { return {}; }
    virtual uint64_t get_buffer_offset() const { return 0; }

    inline const RHIBufferInfo& get_info() const { return info_; }

protected:
    RHIBufferInfo info_;
};

class RHITextureView : public RHIResource {
public:
    RHITextureView(const RHITextureViewInfo& info) : RHIResource(RHI_TEXTURE_VIEW), info_(info) {}

    inline const RHITextureViewInfo& get_info() const { return info_; }

protected:
    friend class RHIDescriptorSet;
    virtual std::optional<uint32_t> register_indexed_srv() { return std::nullopt; }
    RHITextureViewInfo info_;
};

class RHITexture : public RHIResource {
public:
    RHITexture(const RHITextureInfo& info) : RHIResource(RHI_TEXTURE), info_(info) {}

    virtual bool init() { return true; }

    virtual Extent3D mip_extent(uint32_t mip_level);

    inline const TextureSubresourceRange& get_default_subresource_range() const { return default_range_; }
    inline const TextureSubresourceLayers& get_default_subresource_layers() const { return default_layers_; }

    inline const RHITextureInfo& get_info() const { return info_; }

    // Recorded uploads and copies invalidate consumers that cache sampled contents.
    uint64_t copy_revision() const { return copy_revision_.load(std::memory_order_relaxed); }
    void record_copy_write() { copy_revision_.fetch_add(1, std::memory_order_relaxed); }

protected:
    RHITextureInfo info_;

    TextureSubresourceRange default_range_ = {};
    TextureSubresourceLayers default_layers_ = {};

private:
    std::atomic<uint64_t> copy_revision_ = 0;
};

class RHISampler : public RHIResource {
public:
    RHISampler(const RHISamplerInfo& info) : RHIResource(RHI_SAMPLER), info_(info) {}

    virtual bool init() { return true; }

    inline const RHISamplerInfo& get_info() const { return info_; }

protected:
    RHISamplerInfo info_;
};

class RHIShader : public RHIResource {
public:
    RHIShader(const RHIShaderInfo& info) : RHIResource(RHI_SHADER), info_(info) { frequency_ = info.frequency; }

    virtual bool init() { return true; }

    ShaderFrequency get_frequency() const { return frequency_; }
    const ShaderReflectInfo& get_reflect_info() const { return reflect_info_; }
    const RHIShaderInfo& get_info() const { return info_; }

private:
    ShaderFrequency frequency_;

protected:
    RHIShaderInfo info_;
    ShaderReflectInfo reflect_info_;
};

class RHIShaderBindingTable : public RHIResource {
public:
    RHIShaderBindingTable(const RHIShaderBindingTableInfo& info) : RHIResource(RHI_SHADER_BINDING_TABLE), info_(info) {}

    const RHIShaderBindingTableInfo& get_info() const { return info_; }

protected:
    RHIShaderBindingTableInfo info_;
};

class RHITopLevelAccelerationStructure : public RHIResource {
public:
    RHITopLevelAccelerationStructure(const RHITopLevelAccelerationStructureInfo& info)
        : RHIResource(RHI_TOP_LEVEL_ACCELERATION_STRUCTURE), info_(info) {}

    virtual void update(const std::vector<RHIAccelerationStructureInstanceInfo>& instance_infos) = 0;

    const RHITopLevelAccelerationStructureInfo& get_info() const { return info_; }

protected:
    RHITopLevelAccelerationStructureInfo info_;
};

class RHIBottomLevelAccelerationStructure : public RHIResource {
public:
    RHIBottomLevelAccelerationStructure(const RHIBottomLevelAccelerationStructureInfo& info)
        : RHIResource(RHI_BOTTOM_LEVEL_ACCELERATION_STRUCTURE), info_(info) {}

    const RHIBottomLevelAccelerationStructureInfo& get_info() const { return info_; }

protected:
    RHIBottomLevelAccelerationStructureInfo info_;
};

// Root Signature, Descriptors

class RHIRootSignature : public RHIResource {
public:
    RHIRootSignature(const RHIRootSignatureInfo& info) : RHIResource(RHI_ROOT_SIGNATURE), info_(info) {}

    virtual bool init() { return true; }

    virtual RHIDescriptorSetRef create_descriptor_set(uint32_t set) = 0;

    const RHIRootSignatureInfo& get_info() { return info_; }

protected:
    RHIRootSignatureInfo info_;
};

class RHIDescriptorSet : public RHIResource {
public:
    RHIDescriptorSet() : RHIResource(RHI_DESCRIPTOR_SET) {}
    RHIDescriptorSet(RHIRootSignatureRef root, uint32_t set)
        : RHIResource(RHI_DESCRIPTOR_SET), root_signature_(root), set_(set) {}

    virtual RHIDescriptorSet& update_descriptor(const RHIDescriptorUpdateInfo& descriptor_update_info);
    RHIDescriptorSet& write_buffer(uint32_t binding, RHIBufferRef buffer, ResourceType type = RESOURCE_TYPE_UNIFORM_BUFFER,
                                   uint64_t offset = 0, uint64_t range = 0, uint32_t index = 0);
    RHIDescriptorSet& write_texture(uint32_t binding, RHITextureRef texture, ResourceType type = RESOURCE_TYPE_TEXTURE,
                                    uint32_t mip = 0, uint32_t index = 0);
    RHIDescriptorSet& write_sampler(uint32_t binding, RHISamplerRef sampler, uint32_t index = 0);
    std::optional<uint32_t> index_texture(const RHITextureViewRef& view);
    RHIRootSignatureRef get_root_signature() const { return root_signature_; }
    uint32_t get_set() const { return set_; }
    const std::vector<RHIDescriptorUpdateInfo>& get_descriptors() const { return descriptors_; }
    RHIDescriptorSetRef snapshot() const;
    void clear() { descriptors_.clear(); }

    RHIDescriptorSet& update_descriptors(const std::vector<RHIDescriptorUpdateInfo>& descriptor_update_infos) {
        for (auto& info : descriptor_update_infos)
            update_descriptor(info);
        return *this;
    };
protected:
    RHIRootSignatureRef root_signature_;
    uint32_t set_ = 0;
    std::vector<RHIDescriptorUpdateInfo> descriptors_;
};

// Pipeline State

class RHIRenderPass : public RHIResource {
public:
    RHIRenderPass(const RHIRenderPassInfo& info) : RHIResource(RHI_RENDER_PASS), info_(info) {}

    virtual bool init() { return true; }

    const RHIRenderPassInfo& get_info() { return info_; }

protected:
    RHIRenderPassInfo info_;
};

class RHIGraphicsPipeline : public RHIResource {
public:
    RHIGraphicsPipeline(const RHIGraphicsPipelineInfo& info) : RHIResource(RHI_GRAPHICS_PIPELINE), info_(info) {}

    virtual bool init() { return true; }

    const RHIGraphicsPipelineInfo& get_info() { return info_; }

protected:
    RHIGraphicsPipelineInfo info_;
};

class RHIComputePipeline : public RHIResource {
public:
    RHIComputePipeline(const RHIComputePipelineInfo& info) : RHIResource(RHI_COMPUTE_PIPELINE), info_(info) {}

    virtual bool init() { return true; }

    const RHIComputePipelineInfo& get_info() { return info_; }

protected:
    RHIComputePipelineInfo info_;
};

class RHIRayTracingPipeline : public RHIResource {
public:
    RHIRayTracingPipeline(const RHIRayTracingPipelineInfo& info) : RHIResource(RHI_RAY_TRACING_PIPELINE), info_(info) {}

protected:
    RHIRayTracingPipelineInfo info_;
};

// Synchronization

class RHIFence : public RHIResource {
public:
    RHIFence() : RHIResource(RHI_FENCE) {}

    virtual bool init() { return true; }

    virtual void wait() = 0;
    virtual bool is_complete() const = 0;
};

class RHISemaphore : public RHIResource {
public:
    RHISemaphore() : RHIResource(RHI_SEMAPHORE) {}
};
