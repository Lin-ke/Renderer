#include "gpu_cluster_pass.h"
#include "draw_material.h"
#include "hi_z_pyramid.h"
#include "engine/core/utils/cpu_profiler.h"
#include "engine/function/render/render_resource/mesh_clusters.h"
#include "engine/function/render/render_resource/shader_utils.h"
#include "engine/function/render/render_system/render_system.h"
#include "engine/main/engine_context.h"
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <unordered_map>
#include <unordered_set>

namespace render {
namespace {

constexpr uint32_t max_groups_x = 65535;
constexpr uint32_t cluster_threads = 64;
constexpr uint32_t dispatch_args_size = 3 * sizeof(uint32_t);
constexpr uint32_t max_candidates = (1u << 25) - 1;
constexpr uint32_t candidate_masked_raster = 1u << 31;
constexpr uint32_t hardware_sort_buckets = 64 * 2;
constexpr uint32_t masked_draw_offset = sizeof(RHIIndirectCommand);
// Limit transient index storage. The GPU retains the legacy draw above this range count.
constexpr uint32_t indexed_main_capacity = 8192;
constexpr uint32_t indexed_main_dispatch_offset = sizeof(RHIIndexedIndirectCommand);
constexpr uint32_t indexed_main_draw_count_offset = indexed_main_dispatch_offset + dispatch_args_size;
constexpr uint32_t indexed_masked_min_ranges = 1024;
constexpr uint32_t indexed_masked_capacity = 4096;
constexpr uint32_t indexed_masked_scan_offset = 48; // Aligned base for the raw UAV over scan arguments.
constexpr uint32_t indexed_main_scan_block = 128;
constexpr uint32_t indexed_main_scan_blocks = indexed_main_capacity / indexed_main_scan_block;
constexpr uint32_t vrs_tile_edge = 16;
constexpr uint32_t shadow_bins_per_pipeline = 4;
constexpr uint32_t shadow_bins = 2 * shadow_bins_per_pipeline;
constexpr uint32_t casts_shadow = 1;
constexpr uint32_t casts_masked_shadow = 2;
constexpr uint32_t virtual_page_count = virtual_shadow_pages_per_axis * virtual_shadow_pages_per_axis;
static_assert(sizeof(RHIIndirectCommand) == 16);
static_assert(indexed_main_dispatch_offset == 20 && CLUSTER_MAX_VERTICES == 64 && CLUSTER_MAX_TRIANGLES == 124);
static_assert(indexed_main_draw_count_offset == 32);

constexpr RHITextureInfo virtual_shadow_atlas_info() {
    return {.format = FORMAT_R32_SFLOAT, .extent = {virtual_shadow_size, virtual_shadow_size * virtual_shadow_level_count, 1},
        .mip_levels = 1, .type = RESOURCE_TYPE_TEXTURE | RESOURCE_TYPE_RW_TEXTURE};
}

constexpr RHITextureInfo virtual_shadow_table_info() {
    return {.format = FORMAT_R32_SFLOAT,
        .extent = {virtual_shadow_pages_per_axis, virtual_shadow_pages_per_axis * virtual_shadow_level_count, 1},
        .mip_levels = 1, .type = RESOURCE_TYPE_TEXTURE | RESOURCE_TYPE_RW_TEXTURE};
}

struct ViewData {
    Mat4 view_projection;
    Mat4 previous_view_projection = Mat4::Zero();
    Extent2D extent;
    uint32_t candidate_count;
    uint32_t software_edge_limit;
    uint32_t use_history = 0;
    float lod_pixel_error;
    uint32_t use_vrs_history = 0;
    uint32_t shadow_instance_count = 0;
    std::array<uint32_t, shadow_bins> shadow_bin_starts{};
    uint32_t camera_candidate_count;
    std::array<uint32_t, 3> padding{};
};
static_assert(sizeof(ViewData) == 208);

struct Candidate { uint32_t instance, cluster; };
static_assert(sizeof(Candidate) == 8);

struct ClusterMaterial {
    GBufferMaterialData parameters;
    std::array<uint32_t, 8> texture_indices{};
};
static_assert(sizeof(ClusterMaterial) == 112);

bool upload_cluster_materials(std::span<const std::shared_ptr<const DrawMaterial>> materials,
    const RHIDescriptorSetRef& indexed_textures, const RHIBufferRef& buffer) {
    auto backend = EngineContext::rhi();
    const auto fallbacks = GBufferPass::fallback_textures(*EngineContext::render_system());
    std::unordered_map<const RHITexture*, uint32_t> texture_indices;
    std::vector<ClusterMaterial> data(materials.size());
    for (size_t i = 0; i < materials.size(); ++i) {
        const auto& material = *materials[i];
        auto& output = data[i];
        output.parameters = *material.pbr;
        for (uint32_t slot = 0; slot < material.textures.size(); ++slot) {
            const auto& texture = material.textures[slot] ? material.textures[slot] : fallbacks[slot];
            const auto [entry, inserted] = texture_indices.try_emplace(texture.get(), 0);
            if (inserted) {
                auto view = backend->create_texture_view({.texture = texture, .view_type = VIEW_TYPE_2D,
                    .subresource = {.aspect = TEXTURE_ASPECT_COLOR}});
                const auto index = indexed_textures->index_texture(view);
                if (!index) return false;
                entry->second = *index;
            }
            output.texture_indices[slot] = entry->second;
        }
    }
    auto* mapped = buffer->map();
    if (!mapped) return false;
    const auto size = data.size() * sizeof(ClusterMaterial);
    std::memcpy(mapped, data.data(), size);
    buffer->unmap_written_range(0, size);
    return true;
}

struct ClusterMaterialInstance {
    Vec4 inverse_model_x;
    Vec4 inverse_model_y;
    Vec4 inverse_model_z;
    uint32_t material_index;
    float tangent_sign = 1.0f;
    uint32_t shadow_flags = 0;
    uint32_t padding = 0;
};
static_assert(sizeof(ClusterMaterialInstance) == 64);

float model_determinant_sign(const Mat4& model) {
    const auto& m = model.m;
    const float det = m[0][0] * (m[1][1] * m[2][2] - m[1][2] * m[2][1]) -
                      m[0][1] * (m[1][0] * m[2][2] - m[1][2] * m[2][0]) +
                      m[0][2] * (m[1][0] * m[2][1] - m[1][1] * m[2][0]);
    return det < 0.0f ? -1.0f : 1.0f;
}

ClusterMaterialInstance make_material_instance(const DrawBatch& batch, uint32_t material_index) {
    const auto& inv = batch.inv_model_matrix.m;
    return {
        Vec4(inv[0][0], inv[0][1], inv[0][2], 0.0f),
        Vec4(inv[1][0], inv[1][1], inv[1][2], 0.0f),
        Vec4(inv[2][0], inv[2][1], inv[2][2], 0.0f),
        material_index,
        model_determinant_sign(batch.model_matrix)
    };
}

RHITextureInfo vrs_rate_info(Extent2D extent) {
    return {.format = FORMAT_R32_UINT, .extent = {(extent.width + 1) / 2, (extent.height + 1) / 2, 1},
        .type = RESOURCE_TYPE_TEXTURE | RESOURCE_TYPE_RW_TEXTURE};
}

struct ClusterSourceRange {
    uint32_t first_cluster, cluster_count;
    std::array<uint32_t, shadow_bins_per_pipeline> shadow_bin_counts{};
};

struct BufferBinding {
    RHIBufferInfo info{};
    RDGBufferHandle handle{UINT32_MAX};
};

struct VirtualShadowView {
    Mat4 inverse_view_projection;
    Mat4 near_view_projection;
    Mat4 far_view_projection;
    Extent2D receiver_extent;
    uint32_t candidate_count;
    uint32_t invalidate_pages = 0;
    std::array<int32_t, 2 * virtual_shadow_level_count> page_origins{};
    std::array<int32_t, 2 * virtual_shadow_level_count> previous_page_origins{};
};
static_assert(sizeof(VirtualShadowView) == 240);

struct VirtualShadowCaster {
    Mat4 model;
    uint32_t source;
    float alpha_clip;
    RHITextureRef albedo;

    bool operator==(const VirtualShadowCaster&) const = default;
};

struct VirtualShadowFrame {
    VirtualShadowView view;
    VirtualShadowClipmap clipmap;
    RDGBufferHandle constants{UINT32_MAX};
    VirtualShadowMap map;
    RDGTextureHandle residency{UINT32_MAX};
    std::vector<VirtualShadowCaster> casters;
    bool has_writable_albedo = false;
};

enum BufferIndex {
    view_buffer, candidate_buffer, model_buffer, previous_model_buffer,
    material_instance_buffer, material_buffer, cluster_buffer,
    position_buffer, vertex_buffer, triangle_buffer, lod_buffer, material_vertex_buffer, buffer_count
};
constexpr size_t geometry_buffer_count = buffer_count - cluster_buffer;

void record_dispatch(RDGComputePassBuilder& pass, const RHIComputePipelineRef& pipeline, Extent2D groups) {
    pass.execute([pipeline, groups](RDGPassContext ctx) {
        ctx.command->set_compute_pipeline(pipeline);
        ctx.command->bind_descriptor_set(ctx.descriptors[0]);
        ctx.command->dispatch(groups.width, groups.height, 1);
    }).finish();
}

void record_indirect_dispatch(RDGComputePassBuilder& pass, const RHIComputePipelineRef& pipeline,
    RDGBufferHandle arguments, uint32_t offset = 0) {
    pass.indirect_read(arguments, offset, dispatch_args_size).execute([pipeline, arguments, offset](RDGPassContext ctx) {
        ctx.command->set_compute_pipeline(pipeline);
        ctx.command->bind_descriptor_set(ctx.descriptors[0]);
        ctx.command->dispatch_indirect(ctx.execution->resolve(arguments), offset);
    }).finish();
}

Extent2D dispatch_shape(uint32_t groups) {
    return {std::min(groups, max_groups_x), (groups + max_groups_x - 1) / max_groups_x};
}

float max_cluster_edge(const MeshCluster& cluster, const MeshClusterTable& table, std::span<const Vec3> positions) {
    float max_squared = 0;
    for (uint32_t triangle = 0; triangle < cluster.triangle_count; ++triangle) {
        const uint32_t packed = table.packed_triangles[cluster.triangle_offset + triangle];
        const auto& a = positions[table.vertex_indices[cluster.vertex_offset + (packed & 255)]];
        const auto& b = positions[table.vertex_indices[cluster.vertex_offset + ((packed >> 8) & 255)]];
        const auto& c = positions[table.vertex_indices[cluster.vertex_offset + ((packed >> 16) & 255)]];
        const auto ab = b - a;
        const auto bc = c - b;
        const auto ca = a - c;
        max_squared = std::max({max_squared, ab.dot(ab), bc.dot(bc), ca.dot(ca)});
    }
    return std::sqrt(max_squared);
}

}

struct GpuClusterGeometry {
    std::vector<uint8_t> full_detail_sources;
    std::vector<std::shared_ptr<const MeshClusterGeometry>> sources;
    std::vector<ClusterSourceRange> ranges;
    std::vector<MeshCluster> clusters;
    std::vector<MeshClusterLod> lod;
    std::vector<Vec3> positions;
    std::vector<uint32_t> vertices, triangles;
    std::vector<ClusterMaterialVertex> material_vertices;
    std::array<RHIBufferRef, geometry_buffer_count> gpu_buffers;
};

struct GpuClusterFrame {
    std::shared_ptr<GpuClusterGeometry> geometry;
    ViewData view;
    std::vector<Candidate> candidates;
    std::vector<Mat4> models;
    std::vector<uint32_t> object_ids;
    std::vector<ClusterMaterialInstance> material_instances;
    std::vector<std::shared_ptr<const DrawMaterial>> materials;
    std::array<BufferBinding, buffer_count> buffers;
    std::optional<uint64_t> frame_id;
    RDGTextureHandle previous_hi_z{UINT32_MAX}, next_hi_z{UINT32_MAX};
    RDGTextureHandle vrs_rates{UINT32_MAX};
    std::vector<uint32_t> vrs_instance_sources;
    std::array<uint32_t, shadow_bins> shadow_bin_counts{};
    std::optional<VirtualShadowFrame> virtual_shadow;
    bool classify_vrs_rates = false;
    uint32_t vrs_unstable_streak = 0;
};

struct GpuClusterVrsHistory {
    std::weak_ptr<const GpuClusterGeometry> geometry;
    Mat4 view_projection;
    float lod_pixel_error;
    uint32_t software_edge_limit;
    std::vector<Mat4> models;
    std::vector<uint32_t> object_ids, instance_sources;
    std::vector<ClusterMaterialInstance> material_instances;
    std::vector<std::shared_ptr<const DrawMaterial>> materials;
    bool rates_valid = false;
    uint32_t unstable_streak = 0;
};

struct VirtualShadowCache {
    RHITextureRef atlas, residency;
    std::array<RHIBufferRef, FRAMES_IN_FLIGHT> constants;
    std::weak_ptr<GpuClusterGeometry> geometry;
    std::optional<uint64_t> frame_id;
    VirtualShadowClipmap clipmap;
    std::vector<VirtualShadowCaster> casters;
};

bool GpuClusterPass::init(RHIFormat depth_format) {
    auto backend = EngineContext::rhi();
    if (!backend || !backend->supports_int64_buffer_atomics() || !backend->supports_direct_resource_indexing()) return false;
    const auto shader = [&](const char* file, const char* entry, ShaderFrequency frequency) {
        return backend->create_shader({.entry = entry, .frequency = frequency, .code = ShaderUtils::load_builtin_shader(file, entry)});
    };
    const auto compute = [&](Compute& pass, const char* file, const char* entry,
                             uint16_t constant_size = 0, uint32_t constant_binding = 0) {
        auto stage = shader(file, entry, SHADER_FREQUENCY_COMPUTE);
        if (!stage || stage->get_reflect_info().resources.empty()) return false;
        RHIRootSignatureInfo layout;
        if (constant_size)
            layout.add_push_constant({.size = constant_size, .frequency = SHADER_FREQUENCY_COMPUTE, .binding = constant_binding});
        pass.root = backend->create_root_signature(layout.add_entry_from_reflect(stage));
        if (pass.root) pass.pipeline = backend->create_compute_pipeline({.compute_shader = stage, .root_signature = pass.root});
        return bool(pass.pipeline);
    };
    if (!compute(clear_, "cluster_raster", "ClearCS") ||
        !compute(visibility_hi_z_[0], "cluster_hi_z", "ReduceVisibilityHiZCS") ||
        !compute(visibility_hi_z_[1], "cluster_hi_z", "ReduceVisibilityHiZ2CS") ||
        !compute(visibility_hi_z_[2], "cluster_hi_z", "ReduceVisibilityHiZ3CS") ||
        !compute(visibility_hi_z_[3], "cluster_hi_z", "ReduceVisibilityHiZ4CS") ||
        !compute(hi_z_[0], "hi_z", "ReduceHiZCS") ||
        !compute(hi_z_[1], "hi_z", "ReduceHiZ2CS") ||
        !compute(hi_z_[2], "hi_z", "ReduceHiZ3CS") ||
        !compute(hi_z_[3], "hi_z", "ReduceHiZ4CS") ||
        !compute(classify_, "cluster_raster", "ClassifyCS") ||
        !compute(classify_lod_, "cluster_raster", "ClassifyLodCS") ||
        !compute(reset_cluster_cull_work_, "cluster_raster", "ResetClusterCullWorkCS") ||
        !compute(build_main_cluster_dispatch_, "cluster_raster", "BuildMainClusterDispatchCS") ||
        !compute(cull_deferred_clusters_, "cluster_raster", "CullDeferredClustersCS") ||
        !compute(build_post_raster_dispatch_, "cluster_raster", "BuildPostRasterDispatchCS") ||
        !compute(count_raster_ranges_, "cluster_raster", "CountRasterRangesCS") ||
        !compute(reserve_raster_ranges_, "cluster_raster", "ReserveRasterRangesCS") ||
        !compute(scatter_raster_ranges_, "cluster_raster", "ScatterRasterRangesCS") ||
        !compute(software_range_, "cluster_raster", "RasterSoftwareRangeCS")) return false;

    const auto graphics = [&](Graphics& pass, const RHIShaderRef& vertex, const char* entry, RHIGraphicsPipelineInfo info,
                              const char* file = "cluster_raster", bool direct_resources = false, bool shadow_bin = false) {
        auto fragment = entry ? shader(file, entry, SHADER_FREQUENCY_FRAGMENT) : nullptr;
        if (!vertex || (entry && !fragment)) return false;
        RHIRootSignatureInfo layout;
        layout.directly_indexed_resources = direct_resources;
        if (shadow_bin) layout.add_push_constant({.size = sizeof(uint32_t), .frequency = SHADER_FREQUENCY_VERTEX, .binding = 1});
        layout.add_entry_from_reflect(vertex);
        if (fragment) layout.add_entry_from_reflect(fragment);
        pass.root = backend->create_root_signature(layout);
        if (!pass.root) return false;
        info.vertex_shader = vertex;
        info.fragment_shader = std::move(fragment);
        info.root_signature = pass.root;
        pass.pipeline = backend->create_graphics_pipeline(info);
        return bool(pass.pipeline);
    };
    const auto hardware_vertex = shader("cluster_raster", "HardwareRasterVS", SHADER_FREQUENCY_VERTEX);
    RHIGraphicsPipelineInfo hardware_info{};
    hardware_info.rasterizer_state.cull_mode = CULL_MODE_BACK;
    hardware_info.depth_stencil_state.enable_depth_test = true;
    hardware_info.depth_stencil_state.enable_depth_write = true;
    hardware_info.depth_stencil_state.depth_test = COMPARE_FUNCTION_LESS_EQUAL;
    hardware_info.depth_stencil_attachment_format = FORMAT_D32_SFLOAT;
    if (!graphics(hardware_, hardware_vertex, "HardwareRasterPS", hardware_info)) return false;

    const auto init_compact_indexed = [&] {
        if (!compute(reserve_compact_indexed_main_, "cluster_raster", "ReserveCompactIndexedMainRasterRangesCS") ||
            !compute(scan_compact_indexed_main_, "cluster_raster", "ScanCompactIndexedMainBlocksCS") ||
            !compute(finish_compact_indexed_main_, "cluster_raster", "FinishCompactIndexedMainPrefixCS") ||
            !compute(build_compact_indexed_main_, "cluster_raster", "BuildCompactIndexedMainIndicesCS")) return;
        auto indexed_info = hardware_info;
        indexed_info.vertex_shader = shader("cluster_raster", "CompactIndexedMainRasterVS", SHADER_FREQUENCY_VERTEX);
        indexed_info.fragment_shader = shader("cluster_raster", "CompactIndexedMainRasterPS", SHADER_FREQUENCY_FRAGMENT);
        if (!indexed_info.vertex_shader || !indexed_info.fragment_shader) return;
        auto layout = hardware_.root->get_info();
        layout.add_entry_from_reflect(indexed_info.vertex_shader).add_entry_from_reflect(indexed_info.fragment_shader);
        const auto root = backend->create_root_signature(layout);
        if (!root) return;
        indexed_info.root_signature = root;
        auto fallback_info = hardware_.pipeline->get_info();
        fallback_info.root_signature = root;
        const auto fallback = backend->create_graphics_pipeline(fallback_info);
        const auto indexed = backend->create_graphics_pipeline(indexed_info);
        if (!fallback || !indexed) return;
        compact_indexed_main_hardware_ = indexed;
        compact_indexed_main_fallback_ = {root, fallback};
    };
    init_compact_indexed();

    const auto shade_vertex = shader("cluster_vrs", "ShadeVrsVS", SHADER_FREQUENCY_VERTEX);
    RHIGraphicsPipelineInfo shade_info{};
    shade_info.rasterizer_state.cull_mode = CULL_MODE_NONE;
    shade_info.depth_stencil_state.enable_depth_test = true;
    shade_info.depth_stencil_state.enable_depth_write = true;
    shade_info.depth_stencil_state.depth_test = COMPARE_FUNCTION_ALWAYS;
    shade_info.depth_stencil_attachment_format = depth_format;
    if (!compute(classify_vrs_rates_, "cluster_vrs", "ClassifyVrsRatesCS") ||
        !graphics(shade_vrs_, shade_vertex, "ShadeVrsPS", shade_info, "cluster_vrs", true)) return false;
    material_sampler_ = GBufferPass::create_material_sampler();
    if (!material_sampler_) return false;
    indexed_textures_ = shade_vrs_.root->create_descriptor_set(0);
    if (!indexed_textures_) return false;

    hardware_info.rasterizer_state.cull_mode = CULL_MODE_NONE;
    hardware_info.depth_stencil_state.enable_depth_write = false;
    const auto masked_vertex = shader("cluster_raster", "HardwareMaskedVS", SHADER_FREQUENCY_VERTEX);
    graphics(hardware_masked_, masked_vertex, "HardwareMaskedPS", hardware_info, "cluster_raster", true);
    const auto init_compact_masked = [&] {
        if (!hardware_masked_.pipeline || !scan_compact_indexed_main_.pipeline || !finish_compact_indexed_main_.pipeline ||
            !compute(prepare_compact_masked_main_, "cluster_raster", "PrepareCompactIndexedMaskedMainCS") ||
            !compute(build_compact_masked_main_alpha_, "cluster_raster", "BuildCompactIndexedMaskedMainAlphaCS")) return;
        auto indexed_info = hardware_masked_.pipeline->get_info();
        auto fallback_info = indexed_info;
        indexed_info.vertex_shader = shader("cluster_raster", "CompactIndexedMaskedMainAlphaVS", SHADER_FREQUENCY_VERTEX);
        indexed_info.fragment_shader = shader("cluster_raster", "CompactIndexedMaskedMainAlphaPS", SHADER_FREQUENCY_FRAGMENT);
        if (!indexed_info.vertex_shader || !indexed_info.fragment_shader) return;
        auto layout = hardware_masked_.root->get_info();
        layout.add_entry_from_reflect(indexed_info.vertex_shader).add_entry_from_reflect(indexed_info.fragment_shader);
        const auto root = backend->create_root_signature(layout);
        if (!root) return;
        indexed_info.root_signature = root;
        fallback_info.root_signature = root;
        const auto indexed = backend->create_graphics_pipeline(indexed_info);
        const auto fallback = backend->create_graphics_pipeline(fallback_info);
        if (!indexed || !fallback) return;
        compact_masked_main_hardware_ = indexed;
        compact_masked_main_fallback_ = {root, fallback};
    };
    init_compact_masked();

    hardware_info.depth_stencil_state.enable_depth_write = true;
    hardware_info.depth_stencil_state.depth_test = COMPARE_FUNCTION_LESS;
    const auto shadow_vertex = shader("cluster_shadow", "ShadowVS", SHADER_FREQUENCY_VERTEX);
    const auto masked_shadow_vertex = shader("cluster_shadow", "MaskedShadowVS", SHADER_FREQUENCY_VERTEX);
    compute(reset_shadow_draws_, "cluster_shadow", "PrepareShadowDrawsCS", sizeof(Mat4), 2);
    compute(cull_shadow_, "cluster_shadow", "CullShadowClustersCS");
    compute(cull_virtual_shadow_, "cluster_shadow", "CullVirtualShadowClustersCS");
    compute(reset_virtual_shadow_requests_, "virtual_shadow", "ResetVirtualShadowRequestsCS");
    compute(mark_virtual_shadow_pages_, "virtual_shadow", "MarkVirtualShadowPagesCS");
    compute(allocate_virtual_shadow_pages_, "virtual_shadow", "AllocateVirtualShadowPagesCS", sizeof(uint32_t), 1);
    compute(store_virtual_shadow_pages_, "virtual_shadow", "StoreVirtualShadowPagesCS", sizeof(uint32_t), 1);
    graphics(shadow_opaque_, shadow_vertex, nullptr, hardware_info, "cluster_shadow", false, true);
    graphics(shadow_masked_, masked_shadow_vertex, "MaskedShadowPS", hardware_info, "cluster_shadow", true, true);
    return true;
}

bool GpuClusterPass::can_shade(const DrawBatch& batch) const {
    const auto& geometry = batch.cluster_geometry;
    const auto& material = batch.material_snapshot;
    if (!geometry || geometry->clusters.empty() || !geometry->material_vertices ||
        geometry->material_vertices->size() != geometry->positions.size() ||
        !material || !(material->pass_mask & PASS_MASK_DEFERRED_PASS) || (material->pass_mask & PASS_MASK_NPR_FORWARD) ||
        !material->pbr) return false;
    const bool masked = material->pbr->alpha_clip > 0.0f && material->pbr->use_albedo_map > 0.5f;
    return masked ? material->cull_mode == CULL_MODE_NONE && bool(hardware_masked_.pipeline) :
        material->cull_mode == CULL_MODE_BACK;
}

bool GpuClusterPass::can_cast_directional_shadow(const DrawBatch& batch) const {
    if (!reset_shadow_draws_.pipeline || !cull_shadow_.pipeline || !shadow_opaque_.pipeline || !shadow_masked_.pipeline ||
        !batch.vertex_buffer || !batch.index_buffer || !batch.index_count || batch.index_offset || !can_shade(batch)) {
        return false;
    }
    const auto& geometry = *batch.cluster_geometry;
    // A cooked hierarchy can contain simplified triangles. Keep the original indexed mesh for those shadows.
    return !geometry.cluster_lod && uint64_t(geometry.packed_triangles.size()) * 3 == batch.index_count;
}

std::shared_ptr<GpuClusterFrame> GpuClusterPass::build(RDGBuilder& graph, std::span<const DrawBatch> batches,
    const Mat4& view_projection, RDGTextureHandle depth, Extent2D extent, GBufferOutputHandles& gbuffer,
    GpuClusterRasterOptions options, std::optional<uint64_t> frame_id, bool directional_shadow) {
    CPU_PROFILE_SCOPE("GpuClusterBuild");
    const auto pixel_bytes = uint64_t(extent.width) * extent.height * 8;
    if (!supports_shading() || !extent.width || !extent.height || pixel_bytes > UINT32_MAX ||
        !options.software_edge_limit || options.software_edge_limit > 64 ||
        !std::isfinite(options.lod_pixel_error) || options.lod_pixel_error < 0.0f) return nullptr;

    std::unordered_map<const MeshClusterGeometry*, uint32_t> source_indices;
    std::vector<std::shared_ptr<const MeshClusterGeometry>> sources;
    for (const auto& batch : batches) {
        if (!can_shade(batch)) continue;
        const auto& source = batch.cluster_geometry;
        if (source_indices.try_emplace(source.get(), uint32_t(sources.size())).second) sources.push_back(source);
    }
    if (sources.empty()) return nullptr;
    std::vector<uint8_t> full_detail_sources(sources.size());
    for (const auto& batch : batches) {
        if (!batch.pvs_occluder || !can_shade(batch)) continue;
        const auto source = source_indices.find(batch.cluster_geometry.get());
        full_detail_sources[source->second] = 1;
    }
    bool lod_enabled = false;
    if (options.lod_pixel_error > 0.0f) {
        for (size_t i = 0; i < sources.size(); ++i)
            lod_enabled |= !full_detail_sources[i] && sources[i]->cluster_lod.has_value();
    }

    if (!geometry_ || geometry_->sources != sources || (!geometry_->lod.empty()) != lod_enabled ||
        geometry_->full_detail_sources != full_detail_sources) {
        auto geometry = std::make_shared<GpuClusterGeometry>();
        geometry->sources = std::move(sources);
        geometry->full_detail_sources = std::move(full_detail_sources);
        for (size_t i = 0; i < geometry->sources.size(); ++i) {
            const auto& source = geometry->sources[i];
            const auto* hierarchy = lod_enabled && !geometry->full_detail_sources[i] && source->cluster_lod ?
                &*source->cluster_lod : nullptr;
            const auto& table = hierarchy ? static_cast<const MeshClusterTable&>(*hierarchy) : *source;
            if (table.clusters.size() > max_candidates - geometry->clusters.size() ||
                source->positions.size() > UINT32_MAX - geometry->positions.size() ||
                table.vertex_indices.size() > UINT32_MAX - geometry->vertices.size() ||
                table.packed_triangles.size() > UINT32_MAX - geometry->triangles.size()) return nullptr;
            auto& range = geometry->ranges.emplace_back(ClusterSourceRange{
                uint32_t(geometry->clusters.size()), uint32_t(table.clusters.size())});
            for (auto cluster : table.clusters) {
                const auto triangles = cluster.triangle_count;
                const auto bin = triangles <= 16 ? 0 : triangles <= 32 ? 1 : triangles <= 64 ? 2 : 3;
                ++range.shadow_bin_counts[bin];
                cluster.bounds_max.w = max_cluster_edge(cluster, table, source->positions);
                cluster.vertex_offset += uint32_t(geometry->vertices.size());
                cluster.triangle_offset += uint32_t(geometry->triangles.size());
                geometry->clusters.push_back(cluster);
            }
            if (hierarchy) geometry->lod.insert(geometry->lod.end(), hierarchy->selection.begin(), hierarchy->selection.end());
            else if (lod_enabled) geometry->lod.resize(geometry->clusters.size());
            for (uint32_t vertex : table.vertex_indices) geometry->vertices.push_back(uint32_t(geometry->positions.size()) + vertex);
            geometry->positions.insert(geometry->positions.end(), source->positions.begin(), source->positions.end());
            geometry->triangles.insert(geometry->triangles.end(), table.packed_triangles.begin(), table.packed_triangles.end());
            const auto& vertices = *source->material_vertices;
            geometry->material_vertices.insert(geometry->material_vertices.end(), vertices.begin(), vertices.end());
        }
        geometry_ = std::move(geometry);
    }

    uint32_t candidate_count = 0;
    uint32_t camera_candidate_count = 0;
    for (const auto& batch : batches) {
        if ((!batch.pvs_visible && !directional_shadow) || !can_shade(batch)) continue;
        const auto source = source_indices.find(batch.cluster_geometry.get());
        if (source == source_indices.end()) continue;
        const auto& range = geometry_->ranges[source->second];
        if (range.cluster_count > max_candidates - candidate_count) return nullptr;
        candidate_count += range.cluster_count;
        if (batch.pvs_visible) camera_candidate_count += range.cluster_count;
    }
    if (!candidate_count || geometry_->triangles.empty()) return nullptr;

    auto frame = std::make_shared<GpuClusterFrame>();
    frame->geometry = geometry_;
    frame->view = {.view_projection = view_projection, .extent = extent, .candidate_count = candidate_count,
        .software_edge_limit = options.software_edge_limit, .lod_pixel_error = options.lod_pixel_error,
        .camera_candidate_count = camera_candidate_count};
    frame->frame_id = frame_id;
    frame->candidates.reserve(candidate_count);
    std::vector<Candidate> shadow_only_candidates;
    shadow_only_candidates.reserve(candidate_count - camera_candidate_count);
    frame->models.reserve(batches.size());
    frame->object_ids.reserve(batches.size());
    std::unordered_map<const DrawMaterial*, uint32_t> material_indices;
    uint32_t masked_candidate_count = 0;
    for (const auto& batch : batches) {
        if ((!batch.pvs_visible && !directional_shadow) || !can_shade(batch)) continue;
        const auto source = source_indices.find(batch.cluster_geometry.get());
        if (source == source_indices.end()) continue;
        const auto& range = geometry_->ranges[source->second];
        const auto instance = uint32_t(frame->models.size());
        const bool masked = batch.material_snapshot->cull_mode == CULL_MODE_NONE;
        if (masked && batch.pvs_visible) masked_candidate_count += range.cluster_count;
        frame->models.push_back(batch.model_matrix);
        frame->object_ids.push_back(batch.object_id);
        frame->vrs_instance_sources.push_back(source->second);
        const auto [entry, added] = material_indices.try_emplace(batch.material_snapshot.get(), uint32_t(frame->materials.size()));
        if (added) frame->materials.push_back(batch.material_snapshot);
        auto material = make_material_instance(batch, entry->second);
        if (directional_shadow && batch.material_snapshot->cast_shadow && can_cast_directional_shadow(batch)) {
            const bool alpha_clipped = batch.material_snapshot->pbr->alpha_clip > 0.0f &&
                batch.material_snapshot->textures[0] && batch.texcoord_buffer;
            material.shadow_flags = alpha_clipped ? casts_masked_shadow : casts_shadow;
            const auto first_bin = alpha_clipped ? shadow_bins_per_pipeline : 0;
            for (uint32_t bin = 0; bin < shadow_bins_per_pipeline; ++bin)
                frame->shadow_bin_counts[first_bin + bin] += range.shadow_bin_counts[bin];
        }
        frame->material_instances.push_back(material);
        const uint32_t raster_flags = masked ? candidate_masked_raster : 0;
        auto& candidates = batch.pvs_visible ? frame->candidates : shadow_only_candidates;
        for (uint32_t i = 0; i < range.cluster_count; ++i) {
            candidates.push_back({instance, (range.first_cluster + i) | raster_flags});
        }
    }
    frame->candidates.insert(frame->candidates.end(), shadow_only_candidates.begin(), shadow_only_candidates.end());
    const auto declare = [&](BufferIndex slot, const char* name, RHIBufferInfo info) {
        frame->buffers[slot] = {info, graph.create_buffer(name).import(info, RESOURCE_STATE_COMMON).finish()};
    };
    declare(view_buffer, "ClusterView", {.size = sizeof(ViewData), .memory_usage = MEMORY_USAGE_CPU_TO_GPU, .type = RESOURCE_TYPE_UNIFORM_BUFFER});
    declare(candidate_buffer, "ClusterCandidates", {.size = sizeof(Candidate) * frame->candidates.size(), .stride = sizeof(Candidate), .memory_usage = MEMORY_USAGE_CPU_TO_GPU, .type = RESOURCE_TYPE_BUFFER});
    declare(model_buffer, "ClusterInstances", {.size = sizeof(Mat4) * frame->models.size(), .stride = sizeof(Mat4), .memory_usage = MEMORY_USAGE_CPU_TO_GPU, .type = RESOURCE_TYPE_BUFFER});
    declare(previous_model_buffer, "ClusterPreviousInstances", frame->buffers[model_buffer].info);
    declare(material_instance_buffer, "ClusterMaterialInstances", {
        .size = sizeof(ClusterMaterialInstance) * frame->material_instances.size(), .stride = sizeof(ClusterMaterialInstance),
        .memory_usage = MEMORY_USAGE_CPU_TO_GPU, .type = RESOURCE_TYPE_BUFFER});
    declare(material_buffer, "ClusterMaterials", {.size = sizeof(ClusterMaterial) * frame->materials.size(),
        .stride = sizeof(ClusterMaterial), .memory_usage = MEMORY_USAGE_CPU_TO_GPU, .type = RESOURCE_TYPE_BUFFER});
    constexpr uint32_t stride = sizeof(ClusterMaterialVertex);
    declare(material_vertex_buffer, "ClusterPackedMaterialVertices", {
        .size = uint64_t(stride) * geometry_->positions.size(), .stride = stride,
        .memory_usage = MEMORY_USAGE_GPU_ONLY, .type = RESOURCE_TYPE_BUFFER});
    const auto history_info = get_hi_z_texture_info(extent);
    frame->previous_hi_z = graph.create_texture("ClusterPreviousHiZ").import(history_info, RESOURCE_STATE_COMMON).finish();
    frame->next_hi_z = graph.create_texture("ClusterHistoryHiZ").import(history_info, RESOURCE_STATE_COMMON).finish();
    if (!graph.set_texture_final_state(frame->previous_hi_z, RESOURCE_STATE_COMMON) ||
        !graph.set_texture_final_state(frame->next_hi_z, RESOURCE_STATE_COMMON)) return nullptr;
    frame->vrs_rates = graph.create_texture("ClusterVrsRates").import(vrs_rate_info(extent), RESOURCE_STATE_COMMON).finish();
    if (!graph.set_texture_final_state(frame->vrs_rates, RESOURCE_STATE_COMMON)) return nullptr;

    declare(cluster_buffer, "ClusterTable", {.size = sizeof(MeshCluster) * geometry_->clusters.size(), .stride = sizeof(MeshCluster), .memory_usage = MEMORY_USAGE_GPU_ONLY, .type = RESOURCE_TYPE_BUFFER});
    declare(position_buffer, "ClusterPositions", {.size = sizeof(Vec3) * geometry_->positions.size(), .stride = sizeof(Vec3), .memory_usage = MEMORY_USAGE_GPU_ONLY, .type = RESOURCE_TYPE_BUFFER});
    declare(vertex_buffer, "ClusterVertexIndices", {.size = sizeof(uint32_t) * geometry_->vertices.size(), .stride = sizeof(uint32_t), .memory_usage = MEMORY_USAGE_GPU_ONLY, .type = RESOURCE_TYPE_BUFFER});
    declare(triangle_buffer, "ClusterTriangles", {.size = sizeof(uint32_t) * geometry_->triangles.size(), .stride = sizeof(uint32_t), .memory_usage = MEMORY_USAGE_GPU_ONLY, .type = RESOURCE_TYPE_BUFFER});
    if (lod_enabled) declare(lod_buffer, "ClusterLod", {.size = sizeof(MeshClusterLod) * geometry_->lod.size(),
        .stride = sizeof(MeshClusterLod), .memory_usage = MEMORY_USAGE_GPU_ONLY, .type = RESOURCE_TYPE_BUFFER});

    const auto buffer = [&](BufferIndex slot) { return frame->buffers[slot].handle; };
    const auto visibility = graph.create_buffer("ClusterSharedVisibility").size(pixel_bytes).allow_read_write().finish();
    const auto hardware_depth = graph.create_texture("ClusterHardwareDepth").extent({extent.width, extent.height, 1})
        .format(FORMAT_D32_SFLOAT).mip_levels(1).allow_depth_stencil().finish();
    const auto camera_capacity = std::max(camera_candidate_count, 1u);
    const auto states = graph.create_buffer("ClusterVisibilityStates").size(uint64_t(camera_capacity) * sizeof(uint32_t))
        .stride(sizeof(uint32_t)).allow_read_write().finish();
    const auto raster_bin_keys = graph.create_buffer("ClusterRasterBinKeys")
        .size(uint64_t(camera_capacity) * sizeof(uint32_t)).stride(sizeof(uint32_t)).allow_read_write().finish();

    struct ClusterWork {
        RDGBufferHandle list;
        RDGBufferHandle dispatch;
    };
    const auto create_work = [&](const char* phase) {
        const auto list = graph.create_buffer(std::string("ClusterCullWork") + phase)
            .size(uint64_t(camera_candidate_count + 1) * sizeof(uint32_t)).stride(sizeof(uint32_t)).allow_read_write().finish();
        const auto dispatch = graph.create_buffer(std::string("ClusterCullDispatch") + phase)
            .size(dispatch_args_size).allow_read_write().allow_indirect().finish();
        return ClusterWork{list, dispatch};
    };
    const auto main = create_work("Main");
    const auto deferred = create_work("Deferred");
    const auto post_counts = graph.create_buffer("ClusterPostRasterCounts")
        .size(3 * sizeof(uint32_t)).stride(sizeof(uint32_t)).allow_read_write().finish();
    const auto main_bins = graph.create_buffer("ClusterRasterBinCursorsMain")
        .size((hardware_sort_buckets + 2) * sizeof(uint32_t)).stride(sizeof(uint32_t)).allow_read_write().finish();
    auto reset_work = graph.create_compute_pass("ClusterResetCullWork").root_signature(reset_cluster_cull_work_.root)
        .read_write(0, 15, 0, main.list).read_write(0, 16, 0, deferred.list)
        .read_write(0, 17, 0, post_counts).read_write(0, 21, 0, main_bins);
    record_dispatch(reset_work, reset_cluster_cull_work_.pipeline, {1, 1});

    const uint32_t clear_pairs = (extent.width * extent.height + 1) / 2;
    const auto clear_groups = dispatch_shape((clear_pairs + cluster_threads - 1) / cluster_threads);
    auto clear = graph.create_compute_pass("ClusterClearVisibility").root_signature(clear_.root)
        .read(0, 0, 0, buffer(view_buffer)).read_write(0, 0, 0, visibility);
    record_dispatch(clear, clear_.pipeline, clear_groups);

    const auto& classifier = lod_enabled ? classify_lod_ : classify_;
    auto classify = graph.create_compute_pass("ClusterClassify").root_signature(classifier.root)
        .read(0, 0, 0, buffer(view_buffer))
        .read(0, 0, 0, buffer(cluster_buffer), 0, 0, RESOURCE_TYPE_BUFFER)
        .read(0, 1, 0, buffer(candidate_buffer), 0, 0, RESOURCE_TYPE_BUFFER)
        .read(0, 2, 0, buffer(model_buffer), 0, 0, RESOURCE_TYPE_BUFFER)
        .read(0, 7, 0, frame->previous_hi_z)
        .read(0, 16, 0, buffer(previous_model_buffer), 0, 0, RESOURCE_TYPE_BUFFER)
        .read_write(0, 1, 0, states).read_write(0, 15, 0, main.list)
        .read_write(0, 16, 0, deferred.list).read_write(0, 20, 0, raster_bin_keys);
    if (lod_enabled) classify.read(0, 18, 0, buffer(lod_buffer), 0, 0, RESOURCE_TYPE_BUFFER);
    const auto cluster_groups = dispatch_shape((camera_capacity + cluster_threads - 1) / cluster_threads);
    record_dispatch(classify, classifier.pipeline, cluster_groups);

    auto main_dispatch = graph.create_compute_pass("ClusterBuildCullDispatchMain").root_signature(build_main_cluster_dispatch_.root)
        .read(0, 19, 0, main.list, 0, 0, RESOURCE_TYPE_BUFFER)
        .read(0, 21, 0, deferred.list, 0, 0, RESOURCE_TYPE_BUFFER)
        .read_write(0, 18, 0, main.dispatch).read_write(0, 19, 0, deferred.dispatch);
    record_dispatch(main_dispatch, build_main_cluster_dispatch_.pipeline, {1, 1});

    const auto bind_geometry = [&](auto& pass) {
        pass.read(0, 0, 0, buffer(view_buffer))
            .read(0, 0, 0, buffer(cluster_buffer), 0, 0, RESOURCE_TYPE_BUFFER)
            .read(0, 1, 0, buffer(candidate_buffer), 0, 0, RESOURCE_TYPE_BUFFER)
            .read(0, 2, 0, buffer(model_buffer), 0, 0, RESOURCE_TYPE_BUFFER)
            .read(0, 3, 0, buffer(position_buffer), 0, 0, RESOURCE_TYPE_BUFFER)
            .read(0, 4, 0, buffer(vertex_buffer), 0, 0, RESOURCE_TYPE_BUFFER)
            .read(0, 5, 0, buffer(triangle_buffer), 0, 0, RESOURCE_TYPE_BUFFER);
    };
    struct RasterWork {
        RDGBufferHandle software_ranges, hardware_ranges, masked_ranges;
        RDGBufferHandle software_dispatch, hardware_draw;
    };
    struct CompactIndexedWork {
        RDGBufferHandle arguments, indices, count, local_offsets, blocks, ranges;
        std::optional<RDGBufferHandle> alpha;
    };
    const auto create_raster_work = [&](const char* phase) {
        const auto create_ranges = [&](const char* name, uint32_t count) {
            constexpr uint32_t stride = 2 * sizeof(uint32_t);
            return graph.create_buffer(std::string(name) + phase)
                .size(uint64_t(std::max(1u, count)) * stride).stride(stride).allow_read_write().finish();
        };
        const auto dispatch_bytes = std::string_view(phase) == "Post" ? 5 * dispatch_args_size : dispatch_args_size;
        return RasterWork{
            create_ranges("ClusterSoftwareRanges", camera_capacity),
            create_ranges("ClusterHardwareRanges", camera_capacity),
            create_ranges("ClusterMaskedRanges", masked_candidate_count),
            graph.create_buffer(std::string("ClusterSoftwareDispatch") + phase)
                .size(dispatch_bytes).allow_read_write().allow_indirect().finish(),
            graph.create_buffer(std::string("ClusterHardwareDraw") + phase)
                .size(2 * sizeof(RHIIndirectCommand)).allow_read_write().allow_indirect().finish()};
    };
    const auto bind_material_geometry = [&](auto& pass) {
        pass.read(0, 32, 0, buffer(material_vertex_buffer), 0, 0, RESOURCE_TYPE_BUFFER)
            .read(0, 26, 0, buffer(material_instance_buffer), 0, 0, RESOURCE_TYPE_BUFFER)
            .read(0, 27, 0, buffer(material_buffer), 0, 0, RESOURCE_TYPE_BUFFER);
    };
    const auto rasterize = [&](const char* phase, const RasterWork& work, RDGBufferHandle counts, AttachmentLoadOp depth_load,
                               std::optional<CompactIndexedWork> indexed_main = std::nullopt,
                               std::optional<CompactIndexedWork> indexed_masked = std::nullopt) {
        const auto draw_hardware = [&](const char* name, const Graphics& program, RDGBufferHandle ranges, bool masked) {
            const uint32_t offset = masked ? masked_draw_offset : 0;
            const auto& indexed = masked ? indexed_masked : indexed_main;
            const auto& active_program = indexed ? (masked ? compact_masked_main_fallback_ : compact_indexed_main_fallback_) : program;
            const RHIGraphicsPipelineRef indexed_pipeline = indexed ?
                (masked ? compact_masked_main_hardware_ : compact_indexed_main_hardware_) : nullptr;
            auto hardware = graph.create_render_pass(std::string(name) + phase)
                .root_signature(active_program.root)
                .depth_stencil(hardware_depth, masked ? ATTACHMENT_LOAD_OP_LOAD : depth_load,
                    ATTACHMENT_STORE_OP_STORE, 1.0f, 0, {}, masked)
                .read_write(0, 0, 0, visibility)
                .indirect_read(work.hardware_draw, offset, sizeof(RHIIndirectCommand))
                .read(0, 23, 0, ranges, 0, 0, RESOURCE_TYPE_BUFFER);
            bind_geometry(hardware);
            if (indexed) {
                hardware.indirect_read(indexed->arguments, 0, sizeof(RHIIndexedIndirectCommand))
                    .indirect_read(indexed->arguments, indexed_main_draw_count_offset, sizeof(uint32_t)).index_read(indexed->indices)
                    .read(0, 30, 0, indexed->ranges, 0, 0, RESOURCE_TYPE_BUFFER);
                if (indexed->alpha) hardware.read(0, 31, 0, *indexed->alpha, 0, 0, RESOURCE_TYPE_BUFFER);
            }
            if (masked) {
                bind_material_geometry(hardware);
                const auto fallback = GBufferPass::fallback_textures(*EngineContext::render_system())[0];
                std::unordered_set<const RHITexture*> sampled;
                for (const auto& material : frame->materials) {
                    if (material->cull_mode != CULL_MODE_NONE) continue;
                    const auto& albedo = material->textures[0] ? material->textures[0] : fallback;
                    if (sampled.insert(albedo.get()).second) hardware.sample(albedo);
                }
            }
            const auto sampler = masked ? material_sampler_ : nullptr;
            hardware.execute([pipeline = active_program.pipeline, hardware_draw = work.hardware_draw, extent, offset, sampler,
                                 indexed, indexed_pipeline](RDGPassContext ctx) {
                ctx.command->set_viewport({0, 0}, {extent.width, extent.height});
                ctx.command->set_scissor({0, 0}, {extent.width, extent.height});
                ctx.command->set_graphics_pipeline(pipeline);
                if (sampler) ctx.descriptors[0]->write_sampler(0, sampler);
                ctx.command->bind_descriptor_set(ctx.descriptors[0]);
                const auto legacy_arguments = ctx.execution->resolve(hardware_draw);
                if (indexed) {
                    // Submit only active draws. An empty legacy draw can hang in this paired path on DX12.
                    ctx.command->draw_indirect({.arguments = legacy_arguments, .offset = offset, .max_draw_count = 1,
                        .count_buffer = legacy_arguments, .count_offset = offset + offsetof(RHIIndirectCommand, instance_count)});
                    ctx.command->set_graphics_pipeline(indexed_pipeline);
                    ctx.command->bind_descriptor_set(ctx.descriptors[0]);
                    ctx.command->bind_index_buffer(ctx.execution->resolve(indexed->indices), 0);
                    const auto arguments = ctx.execution->resolve(indexed->arguments);
                    ctx.command->draw_indexed_indirect({.arguments = arguments, .max_draw_count = 1,
                        .count_buffer = arguments, .count_offset = indexed_main_draw_count_offset});
                } else {
                    ctx.command->draw_indirect(legacy_arguments, offset, 1);
                }
            }).finish();
        };
        draw_hardware("ClusterHardwareRaster", hardware_, work.hardware_ranges, false);
        if (masked_candidate_count) {
            draw_hardware("ClusterHardwareMaskedRaster", hardware_masked_, work.masked_ranges, true);
        }

        auto software = graph.create_compute_pass(std::string("ClusterSoftwareRaster") + phase)
            .root_signature(software_range_.root)
            .read(0, 23, 0, work.software_ranges, 0, 0, RESOURCE_TYPE_BUFFER)
            .read(0, 24, 0, counts, 0, 0, RESOURCE_TYPE_BUFFER).read_write(0, 0, 0, visibility);
        bind_geometry(software);
        record_indirect_dispatch(software, software_range_.pipeline, work.software_dispatch);
    };

    const auto create_indexed_work = [&](const std::string& prefix, uint32_t capacity, uint32_t argument_bytes) {
        const auto storage = [&](const char* name, uint32_t count, uint32_t stride) {
            return graph.create_buffer(prefix + name).size(uint64_t(count) * stride).stride(stride).allow_read_write().finish();
        };
        const uint64_t index_capacity = uint64_t(capacity) * CLUSTER_MAX_TRIANGLES * 3;
        return CompactIndexedWork{
            graph.create_buffer(prefix + "Args").size(argument_bytes).allow_read_write().allow_indirect().finish(),
            graph.create_buffer(prefix + "Indices").size(index_capacity * sizeof(uint32_t))
                .allow_read_write().allow_index_buffer().finish(),
            storage("RangeCount", 1, sizeof(uint32_t)),
            storage("LocalOffsets", capacity, sizeof(uint32_t)),
            storage("BlockOffsets", 2 * indexed_main_scan_blocks, sizeof(uint32_t)),
            storage("Ranges", capacity, 4 * sizeof(uint32_t)), std::nullopt};
    };

    const auto main_raster = create_raster_work("Main");
    std::optional<CompactIndexedWork> indexed_main;
    const uint32_t indexed_range_capacity = std::min(camera_capacity, indexed_main_capacity);
    if (compact_indexed_main_hardware_ && camera_candidate_count > masked_candidate_count) {
        indexed_main = create_indexed_work("ClusterIndexedMain", indexed_range_capacity,
            indexed_main_draw_count_offset + sizeof(uint32_t));
    }
    std::optional<CompactIndexedWork> indexed_masked;
    const uint32_t indexed_masked_capacity_for_frame = std::min(masked_candidate_count, indexed_masked_capacity);
    if (compact_masked_main_hardware_ && indexed_masked_capacity_for_frame >= indexed_masked_min_ranges) {
        indexed_masked = create_indexed_work("ClusterIndexedMaskedMain", indexed_masked_capacity_for_frame,
            indexed_masked_scan_offset + dispatch_args_size);
        constexpr uint32_t stride = 2 * sizeof(uint32_t);
        indexed_masked->alpha = graph.create_buffer("ClusterIndexedMaskedMainAlpha")
            .size(uint64_t(indexed_masked_capacity_for_frame) * stride).stride(stride).allow_read_write().finish();
    }
    auto count = graph.create_compute_pass("ClusterCountRasterRangesMain")
        .root_signature(count_raster_ranges_.root)
        .read(0, 19, 0, main.list, 0, 0, RESOURCE_TYPE_BUFFER)
        .read(0, 22, 0, raster_bin_keys, 0, 0, RESOURCE_TYPE_BUFFER).read_write(0, 21, 0, main_bins);
    record_indirect_dispatch(count, count_raster_ranges_.pipeline, main.dispatch);
    const auto& reserve_program = indexed_main ? reserve_compact_indexed_main_ : reserve_raster_ranges_;
    auto reserve = graph.create_compute_pass("ClusterReserveRasterRangesMain")
        .root_signature(reserve_program.root).read_write(0, 21, 0, main_bins)
        .read_write(0, 14, 0, main_raster.software_dispatch).read_write(0, 4, 0, main_raster.hardware_draw);
    if (indexed_main) reserve.read_write(0, 27, 0, indexed_main->count);
    record_dispatch(reserve, reserve_program.pipeline, {1, 1});
    if (indexed_masked) {
        auto prepare = graph.create_compute_pass("ClusterPrepareCompactIndexedMaskedMain")
            .root_signature(prepare_compact_masked_main_.root)
            .read_write(0, 4, 0, main_raster.hardware_draw, masked_draw_offset, sizeof(RHIIndirectCommand))
            .read_write(0, 25, 0, indexed_masked->arguments, indexed_masked_scan_offset, dispatch_args_size)
            .read_write(0, 27, 0, indexed_masked->count);
        record_dispatch(prepare, prepare_compact_masked_main_.pipeline, {1, 1});
    }
    auto scatter = graph.create_compute_pass("ClusterScatterRasterRangesMain")
        .root_signature(scatter_raster_ranges_.root)
        .read(0, 0, 0, buffer(cluster_buffer), 0, 0, RESOURCE_TYPE_BUFFER)
        .read(0, 1, 0, buffer(candidate_buffer), 0, 0, RESOURCE_TYPE_BUFFER)
        .read(0, 19, 0, main.list, 0, 0, RESOURCE_TYPE_BUFFER)
        .read(0, 22, 0, raster_bin_keys, 0, 0, RESOURCE_TYPE_BUFFER)
        .read_write(0, 21, 0, main_bins).read_write(0, 22, 0, main_raster.software_ranges)
        .read_write(0, 23, 0, main_raster.hardware_ranges).read_write(0, 24, 0, main_raster.masked_ranges);
    record_indirect_dispatch(scatter, scatter_raster_ranges_.pipeline, main.dispatch);
    const auto add_compact_passes = [&](const CompactIndexedWork& work, RDGBufferHandle ranges, uint32_t capacity, bool masked) {
        const std::string phase = masked ? "MaskedMain" : "Main";
        auto scan = graph.create_compute_pass("ClusterScanCompactIndexed" + phase + "Blocks").root_signature(scan_compact_indexed_main_.root)
            .read(0, 23, 0, ranges, 0, 0, RESOURCE_TYPE_BUFFER)
            .read(0, 25, 0, work.count, 0, 0, RESOURCE_TYPE_BUFFER)
            .read_write(0, 28, 0, work.local_offsets).read_write(0, 29, 0, work.blocks);
        if (masked) record_indirect_dispatch(scan, scan_compact_indexed_main_.pipeline, work.arguments, indexed_masked_scan_offset);
        else record_dispatch(scan, scan_compact_indexed_main_.pipeline,
            {(capacity + indexed_main_scan_block - 1) / indexed_main_scan_block, 1});
        auto finish = graph.create_compute_pass("ClusterFinishCompactIndexed" + phase + "Prefix")
            .root_signature(finish_compact_indexed_main_.root)
            .read(0, 25, 0, work.count, 0, 0, RESOURCE_TYPE_BUFFER)
            .read_write(0, 25, 0, work.arguments, 0, indexed_main_draw_count_offset + sizeof(uint32_t))
            .read_write(0, 29, 0, work.blocks);
        record_dispatch(finish, finish_compact_indexed_main_.pipeline, {1, 1});
        const auto& build = work.alpha ? build_compact_masked_main_alpha_ : build_compact_indexed_main_;
        const auto* build_name = work.alpha ? "ClusterBuildIndexedMaskedMainAlphaIndices" : "ClusterBuildIndexedMainIndices";
        auto build_indices = graph.create_compute_pass(build_name)
            .root_signature(build.root)
            .read(0, 0, 0, buffer(cluster_buffer), 0, 0, RESOURCE_TYPE_BUFFER)
            .read(0, 1, 0, buffer(candidate_buffer), 0, 0, RESOURCE_TYPE_BUFFER)
            .read(0, 5, 0, buffer(triangle_buffer), 0, 0, RESOURCE_TYPE_BUFFER)
            .read(0, 23, 0, ranges, 0, 0, RESOURCE_TYPE_BUFFER)
            .read(0, 28, 0, work.local_offsets, 0, 0, RESOURCE_TYPE_BUFFER)
            .read(0, 29, 0, work.blocks, 0, 0, RESOURCE_TYPE_BUFFER)
            .read_write(0, 26, 0, work.indices).read_write(0, 30, 0, work.ranges);
        if (work.alpha) {
            build_indices.read(0, 26, 0, buffer(material_instance_buffer), 0, 0, RESOURCE_TYPE_BUFFER)
                .read(0, 27, 0, buffer(material_buffer), 0, 0, RESOURCE_TYPE_BUFFER)
                .read_write(0, 31, 0, *work.alpha);
        }
        record_indirect_dispatch(build_indices, build.pipeline, work.arguments, indexed_main_dispatch_offset);
    };
    if (indexed_main) add_compact_passes(*indexed_main, main_raster.hardware_ranges, indexed_range_capacity, false);
    if (indexed_masked) add_compact_passes(*indexed_masked, main_raster.masked_ranges, indexed_masked_capacity_for_frame, true);

    const auto build_pyramid = [&](std::string_view name, RDGTextureHandle pyramid,
                                   RDGBufferHandle indirect_args = RDGBufferHandle{UINT32_MAX}) {
        constexpr uint32_t batch_size = 4;
        const auto subresource = [](uint32_t mip) {
            return TextureSubresourceRange{.aspect = TEXTURE_ASPECT_COLOR, .base_mip_level = mip,
                .level_count = 1, .layer_count = 1};
        };
        uint32_t batch_index = 0;
        for (uint32_t mip = 0; mip < history_info.mip_levels; ++batch_index) {
            const uint32_t mip_count = std::min(batch_size, history_info.mip_levels - mip);
            const auto& program = mip == 0 ? visibility_hi_z_[mip_count - 1] : hi_z_[mip_count - 1];
            auto pass = graph.create_compute_pass(std::string(name) + "_Mip" + std::to_string(mip))
                .root_signature(program.root);
            if (mip == 0) {
                pass.read(0, 0, 0, buffer(view_buffer)).read(0, 0, 0, visibility, 0, 0, RESOURCE_TYPE_BUFFER);
            } else {
                pass.read(0, 0, 0, pyramid, VIEW_TYPE_2D, subresource(mip - 1));
            }
            for (uint32_t i = 0; i < mip_count; ++i) {
                pass.read_write(0, i, 0, pyramid, VIEW_TYPE_2D, subresource(mip + i));
            }
            if (indirect_args != RDGBufferHandle(UINT32_MAX) && batch_index < 4) {
                record_indirect_dispatch(pass, program.pipeline, indirect_args, (batch_index + 1) * dispatch_args_size);
            } else {
                const uint32_t width = std::max(1u, history_info.extent.width >> mip);
                const uint32_t height = std::max(1u, history_info.extent.height >> mip);
                record_dispatch(pass, program.pipeline, {(width + 7) / 8, (height + 7) / 8});
            }
            mip += mip_count;
        }
    };

    rasterize("Main", main_raster, main_bins, ATTACHMENT_LOAD_OP_CLEAR, indexed_main, indexed_masked);
    const auto pyramid = frame->next_hi_z;
    if (auto next_node = graph.get_blackboard().texture("ClusterHistoryHiZ")) {
        graph.get_blackboard().alias_texture("ClusterMainHiZ", next_node);
    }
    build_pyramid("ClusterMainHiZ", pyramid);

    const auto post_raster = create_raster_work("Post");
    auto cull = graph.create_compute_pass("ClusterCullDeferredPost").root_signature(cull_deferred_clusters_.root)
        .read(0, 0, 0, buffer(view_buffer)).read(0, 7, 0, pyramid)
        .read(0, 0, 0, buffer(cluster_buffer), 0, 0, RESOURCE_TYPE_BUFFER)
        .read(0, 1, 0, buffer(candidate_buffer), 0, 0, RESOURCE_TYPE_BUFFER)
        .read(0, 2, 0, buffer(model_buffer), 0, 0, RESOURCE_TYPE_BUFFER)
        .read(0, 21, 0, deferred.list, 0, 0, RESOURCE_TYPE_BUFFER)
        .read(0, 22, 0, raster_bin_keys, 0, 0, RESOURCE_TYPE_BUFFER)
        .read_write(0, 1, 0, states).read_write(0, 21, 0, post_counts)
        .read_write(0, 22, 0, post_raster.software_ranges).read_write(0, 23, 0, post_raster.hardware_ranges)
        .read_write(0, 24, 0, post_raster.masked_ranges);
    record_indirect_dispatch(cull, cull_deferred_clusters_.pipeline, deferred.dispatch);

    auto post_dispatch = graph.create_compute_pass("ClusterBuildRasterDispatchPost").root_signature(build_post_raster_dispatch_.root)
        .read(0, 0, 0, buffer(view_buffer))
        .read(0, 24, 0, post_counts, 0, 0, RESOURCE_TYPE_BUFFER)
        .read_write(0, 14, 0, post_raster.software_dispatch).read_write(0, 4, 0, post_raster.hardware_draw);
    record_dispatch(post_dispatch, build_post_raster_dispatch_.pipeline, {1, 1});
    rasterize("Post", post_raster, post_counts, ATTACHMENT_LOAD_OP_LOAD);

    gbuffer = GBufferPass::create_targets(graph, extent, depth, true);
    auto shade = graph.create_render_pass("ClusterShadeVrsGBuffer").root_signature(shade_vrs_.root)
        .depth_stencil(depth, ATTACHMENT_LOAD_OP_CLEAR, ATTACHMENT_STORE_OP_STORE, 1.0f)
        .read(0, 6, 0, visibility, 0, 0, RESOURCE_TYPE_BUFFER)
        .read(0, 31, 0, frame->vrs_rates)
        .read_write(0, 0, 0, gbuffer.albedo_ao).read_write(0, 1, 0, gbuffer.normal_roughness)
        .read_write(0, 2, 0, gbuffer.material).read_write(0, 4, 0, gbuffer.emission);
    bind_geometry(shade);
    bind_material_geometry(shade);
    const auto fallbacks = GBufferPass::fallback_textures(*EngineContext::render_system());
    std::unordered_set<const RHITexture*> sampled;
    for (const auto& material : frame->materials) {
        for (size_t slot = 0; slot < material->textures.size(); ++slot) {
            const auto& texture = material->textures[slot] ? material->textures[slot] : fallbacks[slot];
            if (sampled.insert(texture.get()).second) shade.sample(texture);
        }
    }
    shade.execute([pipeline = shade_vrs_.pipeline, sampler = material_sampler_, extent](RDGPassContext ctx) {
        ctx.command->set_viewport({0, 0}, {extent.width, extent.height});
        ctx.command->set_scissor({0, 0}, {extent.width, extent.height});
        ctx.command->set_graphics_pipeline(pipeline);
        const auto& descriptors = ctx.descriptors[0];
        descriptors->write_sampler(0, sampler);
        ctx.command->bind_descriptor_set(descriptors);
        ctx.command->draw(3, 1, 0, 0);
    }).finish();
    const Extent2D tiles{(extent.width + vrs_tile_edge - 1) / vrs_tile_edge,
        (extent.height + vrs_tile_edge - 1) / vrs_tile_edge};
    auto rates = graph.create_compute_pass("ClusterClassifyVrsRates").root_signature(classify_vrs_rates_.root).never_cull()
        .read(0, 0, 0, buffer(view_buffer)).read(0, 6, 0, visibility, 0, 0, RESOURCE_TYPE_BUFFER)
        .read(0, 28, 0, gbuffer.albedo_ao).read(0, 29, 0, gbuffer.normal_roughness)
        .read(0, 30, 0, gbuffer.material).read(0, 33, 0, gbuffer.emission)
        .read_write(0, 3, 0, frame->vrs_rates);
    rates.execute([pipeline = classify_vrs_rates_.pipeline, frame, tiles](RDGPassContext ctx) {
        if (!frame->classify_vrs_rates) return;
        ctx.command->set_compute_pipeline(pipeline);
        ctx.command->bind_descriptor_set(ctx.descriptors[0]);
        ctx.command->dispatch(tiles.width, tiles.height, 1);
    }).finish();
    build_pyramid("ClusterHistoryHiZ", frame->next_hi_z, post_raster.software_dispatch);
    gbuffer.cluster_occlusion_hi_z = frame->next_hi_z;
    return frame;
}

bool GpuClusterPass::add_directional_shadow(RDGBuilder& graph, GpuClusterFrame& frame, RDGTextureHandle depth,
    uint32_t size, const Mat4& view_projection, std::optional<VirtualShadowWork> page_work) const {
    uint32_t shadow_cluster_count = 0;
    for (uint32_t bin = 0; bin < shadow_bins; ++bin) {
        frame.view.shadow_bin_starts[bin] = shadow_cluster_count;
        shadow_cluster_count += frame.shadow_bin_counts[bin];
    }
    if (!shadow_cluster_count) return false;
    frame.view.shadow_instance_count = uint32_t(frame.models.size());
    const std::string prefix = !page_work ? "DirectionalShadow" :
        (page_work->level == 0 ? "VirtualShadowNear" : "VirtualShadowFar");
    const auto buffer = [&](BufferIndex slot) { return frame.buffers[slot].handle; };
    constexpr uint32_t arguments_per_pipeline = shadow_bins_per_pipeline * sizeof(RHIIndirectCommand);
    constexpr uint32_t shadow_cluster_stride = 4 * sizeof(uint32_t);
    const auto arguments = graph.create_buffer(prefix + "DrawArgs")
        .size(shadow_bins * sizeof(RHIIndirectCommand)).allow_read_write().allow_indirect().finish();
    const auto visible = graph.create_buffer(prefix + "VisibleClusters")
        .size(uint64_t(shadow_cluster_count) * shadow_cluster_stride)
        .stride(shadow_cluster_stride).allow_read_write().finish();
    const auto transforms = graph.create_buffer(prefix + "Transforms")
        .size(frame.models.size() * sizeof(Mat4)).stride(sizeof(Mat4)).allow_read_write().finish();
    auto reset = graph.create_compute_pass(prefix + (page_work ? "PrepareCasters" : "Prepare"))
        .root_signature(reset_shadow_draws_.root)
        .read(0, 0, 0, buffer(view_buffer)).read(0, 2, 0, buffer(model_buffer), 0, 0, RESOURCE_TYPE_BUFFER)
        .read_write(0, 0, 0, arguments).read_write(0, 2, 0, transforms);
    const auto groups = dispatch_shape((uint32_t(frame.models.size()) + cluster_threads - 1) / cluster_threads);
    reset.execute([pipeline = reset_shadow_draws_.pipeline, groups, projection = view_projection](RDGPassContext ctx) mutable {
        ctx.command->set_compute_pipeline(pipeline);
        ctx.command->bind_descriptor_set(ctx.descriptors[0]);
        ctx.command->push_constants(&projection, sizeof(projection), SHADER_FREQUENCY_COMPUTE);
        ctx.command->dispatch(groups.width, groups.height, 1);
    }).finish();
    const auto& cull_program = page_work ? cull_virtual_shadow_ : cull_shadow_;
    auto cull = graph.create_compute_pass(prefix + (page_work ? "CullCasters" : "CullClusters"))
        .root_signature(cull_program.root)
        .read(0, 0, 0, buffer(view_buffer))
        .read(0, 0, 0, buffer(cluster_buffer), 0, 0, RESOURCE_TYPE_BUFFER)
        .read(0, 1, 0, buffer(candidate_buffer), 0, 0, RESOURCE_TYPE_BUFFER)
        .read(0, 26, 0, buffer(material_instance_buffer), 0, 0, RESOURCE_TYPE_BUFFER)
        .read(0, 33, 0, transforms, 0, 0, RESOURCE_TYPE_BUFFER)
        .read_write(0, 0, 0, arguments).read_write(0, 1, 0, visible);
    if (page_work) {
        cull.read(0, 34, 0, page_work->dirty_mask, 0, 0, RESOURCE_TYPE_BUFFER);
        record_indirect_dispatch(cull, cull_program.pipeline, page_work->dispatch);
    } else {
        record_dispatch(cull, cull_program.pipeline,
            dispatch_shape((frame.view.candidate_count + cluster_threads - 1) / cluster_threads));
    }

    const auto rasterize = [&](const std::string& name, const Graphics& program, bool masked) {
        const auto load = masked ? ATTACHMENT_LOAD_OP_LOAD : ATTACHMENT_LOAD_OP_CLEAR;
        const auto first_bin = masked ? shadow_bins_per_pipeline : 0;
        const auto offset = first_bin * sizeof(RHIIndirectCommand);
        auto pass = graph.create_render_pass(name).root_signature(program.root)
            .depth_stencil(depth, load, ATTACHMENT_STORE_OP_STORE, 1.0f, 0, {TEXTURE_ASPECT_DEPTH, 0, 1, 0, 1})
            .indirect_read(arguments, offset, arguments_per_pipeline)
            .read(0, 3, 0, buffer(position_buffer), 0, 0, RESOURCE_TYPE_BUFFER)
            .read(0, 4, 0, buffer(vertex_buffer), 0, 0, RESOURCE_TYPE_BUFFER)
            .read(0, 5, 0, buffer(triangle_buffer), 0, 0, RESOURCE_TYPE_BUFFER)
            .read(0, 23, 0, visible, 0, 0, RESOURCE_TYPE_BUFFER)
            .read(0, 33, 0, transforms, 0, 0, RESOURCE_TYPE_BUFFER);
        if (masked) {
            pass.read(0, 26, 0, buffer(material_instance_buffer), 0, 0, RESOURCE_TYPE_BUFFER)
                .read(0, 27, 0, buffer(material_buffer), 0, 0, RESOURCE_TYPE_BUFFER)
                .read(0, 32, 0, buffer(material_vertex_buffer), 0, 0, RESOURCE_TYPE_BUFFER);
            std::unordered_set<const RHITexture*> sampled;
            for (const auto& material : frame.materials) {
                const auto& albedo = material->textures[0];
                if (material->cast_shadow && material->pbr->alpha_clip > 0.0f && albedo && sampled.insert(albedo.get()).second) {
                    pass.sample(albedo);
                }
            }
        }
        const auto sampler = masked ? material_sampler_ : nullptr;
        pass.execute([pipeline = program.pipeline, sampler, size, arguments, first_bin,
                         starts = frame.view.shadow_bin_starts, counts = frame.shadow_bin_counts](RDGPassContext ctx) {
            ctx.command->set_viewport({0, 0}, {size, size});
            ctx.command->set_scissor({0, 0}, {size, size});
            ctx.command->set_graphics_pipeline(pipeline);
            if (sampler) ctx.descriptors[0]->write_sampler(0, sampler);
            ctx.command->bind_descriptor_set(ctx.descriptors[0]);
            const auto draw_arguments = ctx.execution->resolve(arguments);
            for (uint32_t bin = first_bin; bin < first_bin + shadow_bins_per_pipeline; ++bin) {
                if (!counts[bin]) continue;
                // SV_InstanceID starts at zero for each DX12 draw.
                auto first_cluster = starts[bin];
                ctx.command->push_constants(&first_cluster, sizeof(first_cluster), SHADER_FREQUENCY_VERTEX);
                ctx.command->draw_indirect(draw_arguments, bin * sizeof(RHIIndirectCommand), 1);
            }
        }).finish();
    };
    rasterize(prefix + (page_work ? "Raster" : "ClusterRaster"), shadow_opaque_, false);
    if (shadow_cluster_count > frame.view.shadow_bin_starts[shadow_bins_per_pipeline])
        rasterize(prefix + (page_work ? "MaskedRaster" : "MaskedClusterRaster"), shadow_masked_, true);
    return true;
}

bool GpuClusterPass::can_build_virtual_shadow(const GpuClusterFrame& frame) const {
    return cull_virtual_shadow_.pipeline && reset_virtual_shadow_requests_.pipeline &&
        mark_virtual_shadow_pages_.pipeline && allocate_virtual_shadow_pages_.pipeline && store_virtual_shadow_pages_.pipeline &&
        std::ranges::any_of(frame.shadow_bin_counts, [](uint32_t count) { return count != 0; });
}

VirtualShadowMap GpuClusterPass::add_virtual_shadow(RDGBuilder& graph, GpuClusterFrame& frame,
    RDGTextureHandle receiver_depth, const Mat4& inverse_view_projection, const VirtualShadowClipmap& clipmap) const {
    auto& vsm = frame.virtual_shadow.emplace();
    vsm.clipmap = clipmap;
    vsm.view = {inverse_view_projection, clipmap.front().view_projection, clipmap.back().view_projection,
        frame.view.extent, frame.view.candidate_count};
    for (uint32_t level = 0; level < clipmap.size(); ++level) {
        std::ranges::copy(clipmap[level].page_origin, vsm.view.page_origins.begin() + 2 * level);
    }
    vsm.constants = graph.create_buffer("VirtualShadowView").import({.size = sizeof(VirtualShadowView),
        .memory_usage = MEMORY_USAGE_CPU_TO_GPU, .type = RESOURCE_TYPE_UNIFORM_BUFFER}, RESOURCE_STATE_COMMON).finish();
    vsm.map.atlas = graph.create_texture("VirtualShadowAtlas").import(virtual_shadow_atlas_info(), RESOURCE_STATE_COMMON).finish();
    const auto table_info = virtual_shadow_table_info();
    vsm.residency = graph.create_texture("VirtualShadowResidency").import(table_info, RESOURCE_STATE_COMMON).finish();
    vsm.map.page_table = graph.create_texture("VirtualShadowPageTable").extent(table_info.extent)
        .format(table_info.format).mip_levels(1).allow_read_write().finish();
    graph.set_texture_final_state(vsm.map.atlas, RESOURCE_STATE_COMMON);
    graph.set_texture_final_state(vsm.residency, RESOURCE_STATE_COMMON);

    for (size_t i = 0; i < frame.material_instances.size(); ++i) {
        const auto& instance = frame.material_instances[i];
        if (!instance.shadow_flags) continue;
        const auto& material = *frame.materials[instance.material_index];
        const auto albedo = instance.shadow_flags == casts_masked_shadow ? material.textures[0] : nullptr;
        const float alpha = albedo ? material.pbr->alpha_clip : 0.0f;
        if (albedo && (albedo->get_info().type & (RESOURCE_TYPE_RW_TEXTURE | RESOURCE_TYPE_RENDER_TARGET))) {
            vsm.has_writable_albedo = true;
        }
        vsm.casters.push_back({frame.models[i], frame.vrs_instance_sources[i], alpha, albedo});
    }

    const auto mask_buffer = [&](const std::string& name, uint32_t levels) {
        return graph.create_buffer(name).size(levels * virtual_page_count / 32 * sizeof(uint32_t))
            .stride(sizeof(uint32_t)).allow_read_write().finish();
    };
    const auto requests = mask_buffer("VirtualShadowRequests", virtual_shadow_level_count);

    auto reset = graph.create_compute_pass("VirtualShadowResetRequests").root_signature(reset_virtual_shadow_requests_.root)
        .read_write(0, 0, 0, requests);
    record_dispatch(reset, reset_virtual_shadow_requests_.pipeline, {1, 1});
    auto mark = graph.create_compute_pass("VirtualShadowMarkPages").root_signature(mark_virtual_shadow_pages_.root)
        .read(0, 0, 0, vsm.constants)
        .read(0, 0, 0, receiver_depth, VIEW_TYPE_2D, {TEXTURE_ASPECT_DEPTH, 0, 1, 0, 1})
        .read_write(0, 0, 0, requests);
    record_dispatch(mark, mark_virtual_shadow_pages_.pipeline,
        {(frame.view.extent.width + 7) / 8, (frame.view.extent.height + 7) / 8});
    const auto depth = graph.create_texture("VirtualShadowRasterDepth").extent({virtual_shadow_size, virtual_shadow_size, 1})
        .format(FORMAT_D32_SFLOAT).mip_levels(1).allow_depth_stencil().finish();
    for (uint32_t level = 0; level < clipmap.size(); ++level) {
        const std::string prefix = level == 0 ? "VirtualShadowNear" : "VirtualShadowFar";
        const auto dirty_mask = mask_buffer(prefix + "DirtyMask", 1);
        const auto dirty_pages = graph.create_buffer(prefix + "DirtyPages").size(virtual_page_count * sizeof(uint32_t))
            .stride(sizeof(uint32_t)).allow_read_write().finish();
        const auto work = graph.create_buffer(prefix + "DispatchArgs").size(2 * dispatch_args_size)
            .allow_read_write().allow_indirect().finish();
        graph.create_compute_pass(prefix + "AllocatePages").root_signature(allocate_virtual_shadow_pages_.root)
            .read(0, 0, 0, vsm.constants).read(0, 3, 0, requests, 0, 0, RESOURCE_TYPE_BUFFER)
            .read_write(0, 1, 0, vsm.residency).read_write(0, 2, 0, dirty_mask)
            .read_write(0, 3, 0, dirty_pages).read_write(0, 4, 0, work).read_write(0, 6, 0, vsm.map.page_table)
            .execute([pipeline = allocate_virtual_shadow_pages_.pipeline, level](RDGPassContext ctx) mutable {
                ctx.command->set_compute_pipeline(pipeline);
                ctx.command->bind_descriptor_set(ctx.descriptors[0]);
                ctx.command->push_constants(&level, sizeof(level), SHADER_FREQUENCY_COMPUTE);
                ctx.command->dispatch(1, 1, 1);
            }).finish();
        add_directional_shadow(graph, frame, depth, virtual_shadow_size, clipmap[level].view_projection,
            VirtualShadowWork{dirty_mask, work, level});
        graph.create_compute_pass(prefix + "StorePages").root_signature(store_virtual_shadow_pages_.root)
            .read(0, 1, 0, depth, VIEW_TYPE_2D, {TEXTURE_ASPECT_DEPTH, 0, 1, 0, 1})
            .read(0, 2, 0, vsm.map.page_table).read(0, 4, 0, dirty_pages, 0, 0, RESOURCE_TYPE_BUFFER)
            .read_write(0, 5, 0, vsm.map.atlas).indirect_read(work, dispatch_args_size, dispatch_args_size)
            .execute([pipeline = store_virtual_shadow_pages_.pipeline, work, level](RDGPassContext ctx) mutable {
                ctx.command->set_compute_pipeline(pipeline);
                ctx.command->bind_descriptor_set(ctx.descriptors[0]);
                ctx.command->push_constants(&level, sizeof(level), SHADER_FREQUENCY_COMPUTE);
                ctx.command->dispatch_indirect(ctx.execution->resolve(work), dispatch_args_size);
            }).finish();
    }
    return vsm.map;
}

bool GpuClusterPass::prepare(GpuClusterFrame& frame, RDGExecution& execution, uint32_t frame_slot) {
    const auto backend = EngineContext::rhi();
    if (!backend) return false;
    auto& geometry = *frame.geometry;
    if (!geometry.gpu_buffers.front()) {
        const std::array<const void*, geometry_buffer_count> data{geometry.clusters.data(), geometry.positions.data(),
            geometry.vertices.data(), geometry.triangles.data(), geometry.lod.data(), geometry.material_vertices.data()};
        std::array<RHIBufferRef, geometry_buffer_count> buffers;
        for (size_t i = 0; i < buffers.size(); ++i) {
            const auto& binding = frame.buffers[cluster_buffer + i];
            if (!binding.info.size) continue;
            buffers[i] = backend->create_static_buffer(binding.info, data[i]);
            if (!buffers[i]) return false;
        }
        geometry.gpu_buffers = std::move(buffers);
    }
    for (size_t i = 0; i < geometry.gpu_buffers.size(); ++i) {
        const auto& buffer = geometry.gpu_buffers[i];
        if (buffer && !execution.bind_external_buffer(frame.buffers[cluster_buffer + i].handle, buffer)) return false;
    }

    if (frame.virtual_shadow) {
        auto& vsm = *frame.virtual_shadow;
        if (!virtual_shadow_cache_) {
            auto cache = std::make_shared<VirtualShadowCache>();
            cache->atlas = backend->create_texture(virtual_shadow_atlas_info());
            cache->residency = backend->create_texture(virtual_shadow_table_info());
            if (!cache->atlas || !cache->residency) return false;
            virtual_shadow_cache_ = std::move(cache);
        }
        auto& cache = *virtual_shadow_cache_;
        const bool reuse = !vsm.has_writable_albedo && frame.frame_id && *frame.frame_id > 0 &&
            cache.frame_id == *frame.frame_id - 1 && cache.geometry.lock() == frame.geometry &&
            cache.casters == vsm.casters;
        for (uint32_t level = 0; level < vsm.clipmap.size(); ++level) {
            const auto& current = vsm.clipmap[level];
            const auto& previous = cache.clipmap[level];
            auto previous_basis = previous.view_projection;
            // Window translation does not change the projection inside overlapping world pages.
            previous_basis.m[3][0] = current.view_projection.m[3][0];
            previous_basis.m[3][1] = current.view_projection.m[3][1];
            if (!reuse || previous_basis != current.view_projection) vsm.view.invalidate_pages |= 1u << level;
            std::ranges::copy(previous.page_origin, vsm.view.previous_page_origins.begin() + 2 * level);
        }
        auto& constants = cache.constants[frame_slot % cache.constants.size()];
        if (!constants) {
            constants = backend->create_buffer({.size = sizeof(VirtualShadowView),
                .memory_usage = MEMORY_USAGE_CPU_TO_GPU, .type = RESOURCE_TYPE_UNIFORM_BUFFER});
        }
        if (!constants || !execution.bind_external_buffer(vsm.constants, constants) ||
            !execution.bind_external_texture(vsm.map.atlas, cache.atlas) ||
            !execution.bind_external_texture(vsm.residency, cache.residency)) return false;
        auto* mapped = constants->map();
        if (!mapped) return false;
        std::memcpy(mapped, &vsm.view, sizeof(vsm.view));
        constants->unmap_written_range(0, sizeof(vsm.view));
    }

    if (!history_textures_[0] || history_extent_ != frame.view.extent) {
        const auto info = get_hi_z_texture_info(frame.view.extent);
        std::array textures{backend->create_texture(info), backend->create_texture(info)};
        if (!textures[0] || !textures[1]) return false;
        history_textures_ = std::move(textures);
        history_extent_ = frame.view.extent;
        history_frame_id_.reset();
        history_read_index_ = 0;
    }
    if (!execution.bind_external_texture(frame.previous_hi_z, history_textures_[history_read_index_]) ||
        !execution.bind_external_texture(frame.next_hi_z, history_textures_[history_read_index_ ^ 1])) return false;
    frame.view.use_history = frame.frame_id && *frame.frame_id != 0 && history_frame_id_ == *frame.frame_id - 1;
    const auto info = vrs_rate_info(frame.view.extent);
    if (!vrs_rates_ || vrs_rates_->get_info().extent != info.extent) {
        vrs_rates_ = backend->create_texture(info);
        vrs_history_.reset();
    }
    if (!vrs_rates_ || !execution.bind_external_texture(frame.vrs_rates, vrs_rates_)) return false;
    bool matches_previous = false;
    if (frame.view.use_history && vrs_history_) {
        const auto& previous = *vrs_history_;
        const auto identical = [](const auto& a, const auto& b) { return std::memcmp(&a, &b, sizeof(a)) == 0; };
        matches_previous = previous.geometry.lock() == frame.geometry &&
            identical(previous.view_projection, frame.view.view_projection) &&
            previous.lod_pixel_error == frame.view.lod_pixel_error &&
            previous.software_edge_limit == frame.view.software_edge_limit &&
            previous.object_ids == frame.object_ids &&
            previous.instance_sources == frame.vrs_instance_sources &&
            std::ranges::equal(previous.models, frame.models, identical) &&
            std::ranges::equal(previous.material_instances, frame.material_instances, identical) &&
            std::ranges::equal(previous.materials, frame.materials, [&](const auto& a, const auto& b) {
                return a->cull_mode == b->cull_mode && a->textures == b->textures && identical(*a->pbr, *b->pbr);
            });
    }
    if (!frame.view.use_history || !vrs_history_) {
        frame.view.use_vrs_history = 0;
        frame.classify_vrs_rates = true;
        frame.vrs_unstable_streak = 0;
    } else if (matches_previous) {
        frame.vrs_unstable_streak = 0;
        frame.view.use_vrs_history = vrs_history_->rates_valid ? 1u : 0u;
        frame.classify_vrs_rates = !vrs_history_->rates_valid;
    } else {
        frame.view.use_vrs_history = 0;
        frame.vrs_unstable_streak = vrs_history_->unstable_streak + 1;
        frame.classify_vrs_rates = frame.vrs_unstable_streak <= 1;
    }

    // Unmatched instances project with a zero matrix and bypass historical occlusion.
    std::vector<Mat4> previous_models(frame.models.size(), Mat4::Zero());
    if (frame.view.use_history) {
        frame.view.previous_view_projection = history_view_projection_;
        for (size_t i = 0; i < frame.object_ids.size(); ++i) {
            if (auto previous = history_models_.find(frame.object_ids[i]); previous != history_models_.end())
                previous_models[i] = previous->second;
        }
    }

    auto& buffers = frame_buffers_[frame_slot % frame_buffers_.size()];
    const std::array<const void*, material_buffer> data{
        &frame.view, frame.candidates.data(), frame.models.data(), previous_models.data(), frame.material_instances.data()};
    for (size_t i = 0; i < buffers.size(); ++i) {
        const auto& binding = frame.buffers[i];
        if (!binding.info.size) continue;
        auto& buffer = buffers[i];
        if (!buffer || buffer->get_info().size < binding.info.size) buffer = backend->create_buffer(binding.info);
        if (!buffer || !execution.bind_external_buffer(binding.handle, buffer)) return false;
        if (i == material_buffer) {
            if (!upload_cluster_materials(frame.materials, indexed_textures_, buffer)) return false;
        } else {
            auto* mapped = buffer->map();
            if (!mapped) return false;
            std::memcpy(mapped, data[i], size_t(binding.info.size));
            buffer->unmap_written_range(0, binding.info.size);
        }
    }
    return true;
}

void GpuClusterPass::publish_history(const GpuClusterFrame& frame) {
    if (!frame.frame_id) return;
    if (frame.virtual_shadow && virtual_shadow_cache_) {
        auto& cache = *virtual_shadow_cache_;
        cache.frame_id = frame.frame_id;
        cache.geometry = frame.geometry;
        cache.clipmap = frame.virtual_shadow->clipmap;
        cache.casters = frame.virtual_shadow->casters;
    }
    // The next frame reads this texture after the submitted write on Graphics.
    history_read_index_ ^= 1;
    history_frame_id_ = frame.frame_id;
    history_view_projection_ = frame.view.view_projection;
    history_models_.clear();
    history_models_.reserve(frame.object_ids.size());
    for (size_t i = 0; i < frame.object_ids.size(); ++i) {
        if (frame.object_ids[i]) history_models_.emplace(frame.object_ids[i], frame.models[i]);
    }
    if (!frame.view.use_vrs_history) {
        vrs_history_ = std::make_shared<GpuClusterVrsHistory>(GpuClusterVrsHistory{
            frame.geometry, frame.view.view_projection, frame.view.lod_pixel_error, frame.view.software_edge_limit,
            frame.models, frame.object_ids,
            frame.vrs_instance_sources, frame.material_instances, frame.materials,
            frame.classify_vrs_rates, frame.vrs_unstable_streak});
    }
}

}
