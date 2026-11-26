#pragma once

#include "engine/function/render/graph/rdg_builder.h"
#include "engine/function/render/render_pass/g_buffer_pass.h"
#include "engine/function/render/render_pass/mesh_pass.h"
#include <array>
#include <memory>
#include <vector>

namespace render {

struct GpuSceneInstance {
    Mat4 model;
    Vec4 bounds_min;
    Vec4 bounds_max;
    Vec4 color;
    uint32_t index_count;
    uint32_t first_index;
    uint32_t vertex_offset;
    uint32_t draw_group;
    uint32_t first_draw;
    uint32_t normal_offset;
    uint32_t texcoord_offset;
    uint32_t tangent_offset;
    Mat4 inv_model;
    uint32_t material_index;
    uint32_t padding[3]{};
};
static_assert(sizeof(GpuSceneInstance) == 224);

struct GpuSceneView {
    Mat4 view_projection;
    uint32_t instance_count;
    uint32_t group_count;
    Extent2D viewport_size{};
    Mat4 view;
    Mat4 proj;
};
static_assert(sizeof(GpuSceneView) == 208);

struct GpuSceneMaterial {
    GBufferMaterialData parameters;
    std::array<uint32_t, 8> texture_indices{};
};
static_assert(sizeof(GpuSceneMaterial) == 96);

bool upload_gpu_materials(std::span<const std::shared_ptr<const DrawMaterial>> materials,
    const RHIDescriptorSetRef& indexed_textures, const RHIBufferRef& buffer);

// Created from an immutable packet on Render; physical bindings are filled on Device.
class GpuSceneFrame {
public:
    static std::shared_ptr<GpuSceneFrame> create(const std::vector<DrawBatch>& instances, const Mat4& view_projection,
        RHIDescriptorSetRef indexed_textures = {});
    bool bind(RDGBuilder& graph) const;
    void record_uploads(RDGPassContext context) const;
    uint32_t instance_count() const { return static_cast<uint32_t>(instances_.size()); }

private:
    friend class GpuScene;
    friend class GpuDrivenPass;
    struct DrawGroup {
        std::array<RHIBufferRef, 4> attributes;
        RHIBufferRef indices;
        RasterizerCullMode cull_mode = CULL_MODE_NONE;
        bool writes_prepass = false;
        uint32_t first_draw = 0;
        uint32_t capacity = 0;
    };
    std::vector<DrawBatch> instances_;
    std::vector<DrawGroup> groups_;
    std::vector<uint32_t> instance_groups_;
    std::vector<std::shared_ptr<const DrawMaterial>> materials_;
    std::vector<uint32_t> material_indices_;
    RHIDescriptorSetRef indexed_textures_;
    GpuSceneView view_{};
    RHIBufferInfo instance_info_{}, upload_info_{}, view_info_{};
    RDGBufferHandle instances_handle_{UINT32_MAX}, upload_handle_{UINT32_MAX}, view_handle_{UINT32_MAX};
    RHIBufferRef instances_buffer_, upload_buffer_, view_buffer_;
    RHIBufferInfo material_info_{};
    RDGBufferHandle material_handle_{UINT32_MAX};
    RHIBufferRef material_buffer_;
    bool prepared_ = false;
    bool debug_colors_ = false;
};

// Device-owned scene data. Frame buffers may be updated only after the slot fence.
class GpuScene {
public:
    bool prepare(GpuSceneFrame& frame, uint32_t frame_slot);
private:
    bool prepare_materials(GpuSceneFrame& frame);
    struct FrameBuffers { RHIBufferRef upload, instances, view, materials; };
    std::array<FrameBuffers, FRAMES_IN_FLIGHT> frames_;
};

}
