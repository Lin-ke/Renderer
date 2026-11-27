#include "gpu_cluster_pass.h"
#include "draw_material.h"
#include "hi_z_pyramid.h"
#include "engine/core/utils/cpu_profiler.h"
#include "engine/core/utils/profile_session.h"
#include "engine/function/render/render_resource/mesh_clusters.h"
#include "engine/function/render/render_resource/shader_utils.h"
#include "engine/function/render/render_system/gpu_scene.h"
#include "engine/function/render/render_system/render_system.h"
#include "engine/main/engine_context.h"
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <iterator>
#include <unordered_map>
#include <unordered_set>

namespace render {
namespace {

constexpr uint32_t max_groups_x = 65535;
constexpr uint32_t cluster_threads = 64;
constexpr uint32_t dispatch_args_size = 3 * sizeof(uint32_t);
constexpr uint32_t max_candidates = (1u << 25) - 1;
constexpr uint32_t candidate_masked_raster = 1u << 31;
constexpr uint32_t candidate_cpu_outside = 1u << 30;
constexpr uint32_t hardware_sort_buckets = 64 * 2;
constexpr uint32_t hardware_triangle_buckets = 4;
constexpr uint32_t max_binned_hardware_draws = hardware_sort_buckets * hardware_triangle_buckets;
constexpr uint32_t masked_draw_offset = sizeof(RHIIndirectCommand);
constexpr uint32_t binned_masked_draw_offset = max_binned_hardware_draws * sizeof(RHIIndirectCommand);
constexpr uint32_t binned_draw_count_offset = binned_masked_draw_offset + sizeof(RHIIndirectCommand);
constexpr uint32_t raster_cull_backfaces = 1;
constexpr uint32_t raster_bin_hardware_triangles = 2;
constexpr uint32_t vrs_tile_edge = 16;

struct ViewData {
    Mat4 view_projection;
    Mat4 previous_view_projection = Mat4::Zero();
    Extent2D extent;
    uint32_t candidate_count;
    uint32_t software_edge_limit;
    uint32_t use_history = 0;
    float lod_pixel_error;
    uint32_t raster_flags = 0;
    uint32_t use_vrs_history = 0;
};
static_assert(sizeof(ViewData) == 160);

struct Candidate { uint32_t instance, cluster; };
static_assert(sizeof(Candidate) == 8);

struct ClusterMaterialInstance {
    Vec4 inverse_model_x;
    Vec4 inverse_model_y;
    Vec4 inverse_model_z;
    uint32_t material_index;
    float tangent_sign = 1.0f;
    uint32_t padding[2]{};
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

struct PackedClusterMaterialVertex {
    uint32_t normal, tangent;
    Vec2 uv;
};
static_assert(sizeof(PackedClusterMaterialVertex) == 16);

bool can_pack_material_vertex(const ClusterMaterialVertex& vertex) {
    const auto fits = [](Vec3 value) {
        constexpr float limit = 1.00001f;
        return std::abs(value.x) <= limit && std::abs(value.y) <= limit && std::abs(value.z) <= limit;
    };
    const float sign = vertex.tangent.w;
    return fits(vertex.normal) && fits(vertex.tangent.xyz()) && (sign == -1.0f || sign == 0.0f || sign == 1.0f);
}

PackedClusterMaterialVertex pack_material_vertex(const ClusterMaterialVertex& vertex) {
    const auto pack_snorm10 = [](Vec3 value) {
        const auto field = [](float component) {
            return uint32_t(int32_t(std::round(std::clamp(component, -1.0f, 1.0f) * 511.0f))) & 1023u;
        };
        return field(value.x) | (field(value.y) << 10) | (field(value.z) << 20);
    };
    const auto sign = uint32_t(int32_t(vertex.tangent.w)) & 3u;
    return {pack_snorm10(vertex.normal), pack_snorm10(vertex.tangent.xyz()) | (sign << 30), vertex.uv};
}

RHITextureInfo vrs_rate_info(Extent2D extent) {
    return {.format = FORMAT_R32_UINT, .extent = {(extent.width + 1) / 2, (extent.height + 1) / 2, 1},
        .type = RESOURCE_TYPE_TEXTURE | RESOURCE_TYPE_RW_TEXTURE};
}

struct ClusterSourceRange {
    uint32_t first_cluster, cluster_count;
    std::optional<BoundingBox> bounds;
};

std::optional<BoundingBox> cluster_source_bounds(std::span<const MeshCluster> clusters) {
    if (clusters.empty()) return std::nullopt;
    BoundingBox bounds{clusters.front().bounds_min.xyz(), clusters.front().bounds_max.xyz()};
    for (const auto& cluster : clusters) {
        const Vec3 lo = cluster.bounds_min.xyz();
        const Vec3 hi = cluster.bounds_max.xyz();
        if (!std::isfinite(lo.x) || !std::isfinite(lo.y) || !std::isfinite(lo.z) ||
            !std::isfinite(hi.x) || !std::isfinite(hi.y) || !std::isfinite(hi.z) ||
            lo.x > hi.x || lo.y > hi.y || lo.z > hi.z) return std::nullopt;
        bounds.min = bounds.min.cwiseMin(lo);
        bounds.max = bounds.max.cwiseMax(hi);
    }
    return bounds;
}

bool outside_cluster_view(const BoundingBox& bounds, const Mat4& local_to_clip) {
    const Vec4 x = local_to_clip.col(0);
    const Vec4 y = local_to_clip.col(1);
    const Vec4 z = local_to_clip.col(2);
    const Vec4 w = local_to_clip.col(3);
    const Vec4 absolute_corner(std::max(std::abs(bounds.min.x), std::abs(bounds.max.x)),
        std::max(std::abs(bounds.min.y), std::abs(bounds.max.y)),
        std::max(std::abs(bounds.min.z), std::abs(bounds.max.z)), 1.0f);
    float max_clip_magnitude = 1.0f;
    for (const auto& axis : {x, y, z, w}) {
        const Vec4 absolute_axis(std::abs(axis.x), std::abs(axis.y), std::abs(axis.z), std::abs(axis.w));
        const float magnitude = absolute_axis.dot(absolute_corner);
        if (!std::isfinite(magnitude)) return false;
        max_clip_magnitude = std::max(max_clip_magnitude, magnitude);
    }
    // Bound the shader's per-corner clip epsilon and allow for CPU/GPU rounding.
    const float epsilon = 2e-5f * max_clip_magnitude;
    for (const auto& plane : {w + x, w - x, w + y, w - y, z, w - z}) {
        const Vec4 support(plane.x >= 0.0f ? bounds.max.x : bounds.min.x,
            plane.y >= 0.0f ? bounds.max.y : bounds.min.y,
            plane.z >= 0.0f ? bounds.max.z : bounds.min.z, 1.0f);
        if (plane.dot(support) < -epsilon) return true;
    }
    return false;
}

struct BufferBinding {
    RHIBufferInfo info{};
    RDGBufferHandle handle{UINT32_MAX};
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
        ctx.command->dispatch_indirect(ctx.builder->resolve(arguments), offset);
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
    std::vector<std::shared_ptr<const MeshClusterGeometry>> sources;
    std::vector<ClusterSourceRange> ranges;
    std::vector<MeshCluster> clusters;
    std::vector<MeshClusterLod> lod;
    std::vector<Vec3> positions;
    std::vector<uint32_t> vertices, triangles;
    std::vector<ClusterMaterialVertex> material_vertices;
    std::vector<PackedClusterMaterialVertex> packed_material_vertices;
    bool packing_requested = false;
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
    bool classify_vrs_rates = false;
    uint32_t vrs_unstable_streak = 0;
};

struct GpuClusterVrsHistory {
    std::weak_ptr<const GpuClusterGeometry> geometry;
    Mat4 view_projection;
    float lod_pixel_error;
    uint32_t software_edge_limit;
    uint32_t raster_flags;
    std::vector<Mat4> models;
    std::vector<uint32_t> object_ids, instance_sources;
    std::vector<ClusterMaterialInstance> material_instances;
    std::vector<std::shared_ptr<const DrawMaterial>> materials;
    bool rates_valid = false;
    uint32_t unstable_streak = 0;
};

bool GpuClusterPass::init(RHIFormat color_format, RHIFormat depth_format) {
    auto backend = EngineContext::rhi();
    if (!backend || !backend->supports_int64_buffer_atomics()) return false;
    const auto shader = [&](const char* file, const char* entry, ShaderFrequency frequency) {
        return backend->create_shader({.entry = entry, .frequency = frequency, .code = ShaderUtils::load_builtin_shader(file, entry)});
    };
    const auto compute = [&](Compute& pass, const char* file, const char* entry) {
        auto stage = shader(file, entry, SHADER_FREQUENCY_COMPUTE);
        if (!stage || stage->get_reflect_info().resources.empty()) return false;
        RHIRootSignatureInfo layout;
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
    compute(classify_cpu_frustum_, "cluster_raster", "ClassifyCpuFrustumCS");
    compute(classify_lod_cpu_frustum_, "cluster_raster", "ClassifyLodCpuFrustumCS");

    const auto graphics = [&](Graphics& pass, const RHIShaderRef& vertex, const char* entry, RHIGraphicsPipelineInfo info,
                              const char* file = "cluster_raster", bool direct_resources = false) {
        auto fragment = shader(file, entry, SHADER_FREQUENCY_FRAGMENT);
        if (!vertex || !fragment) return false;
        RHIRootSignatureInfo layout;
        layout.directly_indexed_resources = direct_resources;
        pass.root = backend->create_root_signature(layout.add_entry_from_reflect(vertex).add_entry_from_reflect(fragment));
        if (!pass.root) return false;
        info.vertex_shader = vertex;
        info.fragment_shader = std::move(fragment);
        info.root_signature = pass.root;
        pass.pipeline = backend->create_graphics_pipeline(info);
        return bool(pass.pipeline);
    };
    const auto hardware_vertex = shader("cluster_raster", "HardwareRasterVS", SHADER_FREQUENCY_VERTEX);
    RHIGraphicsPipelineInfo hardware_info{};
    hardware_info.rasterizer_state.cull_mode = CULL_MODE_NONE;
    hardware_info.depth_stencil_state.enable_depth_test = true;
    hardware_info.depth_stencil_state.enable_depth_write = true;
    hardware_info.depth_stencil_state.depth_test = COMPARE_FUNCTION_LESS_EQUAL;
    hardware_info.depth_stencil_attachment_format = FORMAT_D32_SFLOAT;
    if (!graphics(hardware_, hardware_vertex, "HardwareRasterPS", hardware_info)) return false;
    const auto binned_vertex = shader("cluster_raster", "HardwareBinnedRasterVS", SHADER_FREQUENCY_VERTEX);
    auto binned_info = hardware_info;
    binned_info.vertex_input_state.vertex_elements = {{.stream_index = 0, .format = FORMAT_R32G32_UINT,
        .stride = 2 * sizeof(uint32_t), .use_instance_index = true, .semantic_name = "CLUSTER_RANGE"}};
    graphics(hardware_binned_, binned_vertex, "HardwareRasterPS", binned_info);

    const auto resolve_vertex = shader("cluster_raster", "ResolveVS", SHADER_FREQUENCY_VERTEX);
    RHIGraphicsPipelineInfo info{};
    info.rasterizer_state.cull_mode = CULL_MODE_NONE;
    info.depth_stencil_state.enable_depth_test = true;
    info.depth_stencil_state.enable_depth_write = true;
    info.depth_stencil_state.depth_test = COMPARE_FUNCTION_ALWAYS;
    info.color_attachment_formats[0] = color_format;
    info.depth_stencil_attachment_format = depth_format;
    if (!graphics(resolve_, resolve_vertex, "ResolvePS", info)) return false;
    if (backend->supports_direct_resource_indexing()) {
        hardware_info.rasterizer_state.cull_mode = CULL_MODE_BACK;
        binned_info.rasterizer_state.cull_mode = CULL_MODE_BACK;
        graphics(hardware_binned_backface_cull_, binned_vertex, "HardwareRasterPS", binned_info);
        info.color_attachment_formats[0] = GBufferPass::get_albedo_ao_format();
        info.color_attachment_formats[1] = GBufferPass::get_normal_roughness_format();
        info.color_attachment_formats[2] = GBufferPass::get_material_emission_format();
        if (graphics(hardware_backface_cull_, hardware_vertex, "HardwareRasterPS", hardware_info) &&
            graphics(resolve_material_, resolve_vertex, "ResolveMaterialPS", info, "cluster_shading", true)) {
            material_sampler_ = GBufferPass::create_material_sampler();
            if (material_sampler_) indexed_textures_ = resolve_material_.root->create_descriptor_set(0);
        }
        if (indexed_textures_) {
            hardware_info.rasterizer_state.cull_mode = CULL_MODE_NONE;
            hardware_info.depth_stencil_state.enable_depth_write = false;
            const auto masked_vertex = shader("cluster_raster", "HardwareMaskedVS", SHADER_FREQUENCY_VERTEX);
            graphics(hardware_masked_, masked_vertex, "HardwareMaskedPS", hardware_info, "cluster_raster", true);
            const auto masked_packed = shader("cluster_raster", "HardwareMaskedPackedVS", SHADER_FREQUENCY_VERTEX);
            graphics(hardware_masked_packed_, masked_packed, "HardwareMaskedPS", hardware_info, "cluster_raster", true);
            graphics(resolve_packed_material_, resolve_vertex, "ResolvePackedMaterialPS", info, "cluster_shading", true);

            info.color_attachment_formats = {};
            if (compute(classify_vrs_rates_, "cluster_vrs", "ClassifyVrsRatesCS")) {
                graphics(shade_vrs_, resolve_vertex, "ShadeVrsPS", info, "cluster_vrs", true);
                graphics(shade_packed_vrs_, resolve_vertex, "ShadePackedVrsPS", info, "cluster_vrs", true);
            }
        }
    }
    return true;
}

bool GpuClusterPass::can_shade(const DrawBatch& batch) const {
    const auto& geometry = batch.cluster_geometry;
    const auto& material = batch.material_snapshot;
    if (!geometry || geometry->clusters.empty() || geometry->material_vertices.size() != geometry->positions.size() ||
        !material || !(material->pass_mask & PASS_MASK_DEFERRED_PASS) || (material->pass_mask & PASS_MASK_NPR_FORWARD) ||
        !material->pbr) return false;
    const bool masked = material->pbr->alpha_clip > 0.0f && material->pbr->use_albedo_map > 0.5f;
    return masked ? material->cull_mode == CULL_MODE_NONE && bool(hardware_masked_.pipeline) :
        material->cull_mode == CULL_MODE_BACK;
}

std::shared_ptr<GpuClusterFrame> GpuClusterPass::build(RDGBuilder& graph, std::span<const DrawBatch> batches,
    const Mat4& view_projection, RDGTextureHandle color, RDGTextureHandle depth, Extent2D extent,
    GpuClusterRasterOptions options, std::optional<uint64_t> frame_id, GBufferOutputHandles* gbuffer) {
    CPU_PROFILE_SCOPE("GpuClusterBuild");
    const auto pixel_bytes = uint64_t(extent.width) * extent.height * 8;
    if (!is_ready() || !extent.width || !extent.height || pixel_bytes > UINT32_MAX ||
        !options.software_edge_limit || options.software_edge_limit > 64 ||
        !std::isfinite(options.lod_pixel_error) || options.lod_pixel_error < 0.0f) return nullptr;
    if (gbuffer && !supports_shading()) return nullptr;

    const auto supported = [this, gbuffer](const DrawBatch& batch) {
        return gbuffer ? can_shade(batch) : batch.cluster_geometry && !batch.cluster_geometry->clusters.empty();
    };
    std::unordered_map<const MeshClusterGeometry*, uint32_t> source_indices;
    std::vector<std::shared_ptr<const MeshClusterGeometry>> sources;
    for (const auto& batch : batches) {
        if (!supported(batch)) continue;
        const auto& source = batch.cluster_geometry;
        if (source_indices.try_emplace(source.get(), uint32_t(sources.size())).second) sources.push_back(source);
    }
    if (sources.empty()) return nullptr;
    const bool lod_enabled = options.lod_pixel_error > 0.0f && std::ranges::any_of(sources, [](const auto& source) {
        return source->cluster_lod.has_value();
    });

    const bool packing_requested = gbuffer && options.packed_material_vertices && resolve_packed_material_.pipeline &&
        hardware_masked_packed_.pipeline;
    if (!geometry_ || geometry_->sources != sources || (!geometry_->lod.empty()) != lod_enabled ||
        geometry_->packing_requested != packing_requested ||
        (!geometry_->material_vertices.empty() || !geometry_->packed_material_vertices.empty()) != bool(gbuffer)) {
        auto geometry = std::make_shared<GpuClusterGeometry>();
        geometry->sources = std::move(sources);
        geometry->packing_requested = packing_requested;
        const bool pack_vertices = packing_requested && std::ranges::all_of(geometry->sources, [](const auto& source) {
            return std::ranges::all_of(source->material_vertices, can_pack_material_vertex);
        });
        for (const auto& source : geometry->sources) {
            const auto* hierarchy = lod_enabled && source->cluster_lod ? &*source->cluster_lod : nullptr;
            const auto& table = hierarchy ? static_cast<const MeshClusterTable&>(*hierarchy) : *source;
            if (table.clusters.size() > max_candidates - geometry->clusters.size() ||
                source->positions.size() > UINT32_MAX - geometry->positions.size() ||
                table.vertex_indices.size() > UINT32_MAX - geometry->vertices.size() ||
                table.packed_triangles.size() > UINT32_MAX - geometry->triangles.size()) return nullptr;
            geometry->ranges.push_back({uint32_t(geometry->clusters.size()), uint32_t(table.clusters.size()),
                cluster_source_bounds(table.clusters)});
            for (auto cluster : table.clusters) {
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
            if (pack_vertices) {
                std::ranges::transform(source->material_vertices, std::back_inserter(geometry->packed_material_vertices), pack_material_vertex);
            } else if (gbuffer) {
                geometry->material_vertices.insert(geometry->material_vertices.end(),
                    source->material_vertices.begin(), source->material_vertices.end());
            }
        }
        geometry_ = std::move(geometry);
    }

    uint32_t candidate_count = 0;
    for (const auto& batch : batches) {
        if (!supported(batch)) continue;
        const auto source = source_indices.find(batch.cluster_geometry.get());
        if (source == source_indices.end()) continue;
        const auto& range = geometry_->ranges[source->second];
        if (range.cluster_count > max_candidates - candidate_count) return nullptr;
        candidate_count += range.cluster_count;
    }
    if (!candidate_count || geometry_->triangles.empty()) return nullptr;

    const bool use_packed_vertices = !geometry_->packed_material_vertices.empty();
    const auto& vrs_program = use_packed_vertices ? shade_packed_vrs_ : shade_vrs_;
    const bool use_vrs = gbuffer && options.software_vrs &&
        classify_vrs_rates_.pipeline && vrs_program.pipeline;
    const auto& binned_hardware = gbuffer ? hardware_binned_backface_cull_ : hardware_binned_;
    const bool use_triangle_bins = options.hardware_triangle_bins && binned_hardware.pipeline;
    const auto& cpu_classifier = lod_enabled ? classify_lod_cpu_frustum_ : classify_cpu_frustum_;
    const bool use_cpu_frustum = options.cpu_instance_frustum && cpu_classifier.pipeline;

    auto frame = std::make_shared<GpuClusterFrame>();
    frame->geometry = geometry_;
    frame->view = {.view_projection = view_projection, .extent = extent, .candidate_count = candidate_count,
        .software_edge_limit = options.software_edge_limit, .lod_pixel_error = options.lod_pixel_error,
        .raster_flags = (gbuffer ? raster_cull_backfaces : 0) | (use_triangle_bins ? raster_bin_hardware_triangles : 0)};
    frame->frame_id = frame_id;
    frame->candidates.reserve(candidate_count);
    frame->models.reserve(batches.size());
    frame->object_ids.reserve(batches.size());
    std::unordered_map<const DrawMaterial*, uint32_t> material_indices;
    uint32_t masked_candidate_count = 0;
    uint32_t cpu_rejected_instances = 0, cpu_rejected_candidates = 0;
    for (const auto& batch : batches) {
        if (!supported(batch)) continue;
        const auto source = source_indices.find(batch.cluster_geometry.get());
        if (source == source_indices.end()) continue;
        const auto& range = geometry_->ranges[source->second];
        const auto instance = uint32_t(frame->models.size());
        const bool masked = gbuffer && batch.material_snapshot->cull_mode == CULL_MODE_NONE;
        if (masked) masked_candidate_count += range.cluster_count;
        frame->models.push_back(batch.model_matrix);
        frame->object_ids.push_back(batch.object_id);
        if (use_vrs) frame->vrs_instance_sources.push_back(source->second);
        if (gbuffer) {
            const auto [entry, added] = material_indices.try_emplace(batch.material_snapshot.get(), uint32_t(frame->materials.size()));
            if (added) frame->materials.push_back(batch.material_snapshot);
            frame->material_instances.push_back(make_material_instance(batch, entry->second));
        }
        uint32_t raster_flags = masked ? candidate_masked_raster : 0;
        if (use_cpu_frustum && range.bounds && outside_cluster_view(*range.bounds, batch.model_matrix * view_projection)) {
            // Store the instance decision in the existing candidate flags without changing primitive IDs.
            raster_flags |= candidate_cpu_outside;
            ++cpu_rejected_instances;
            cpu_rejected_candidates += range.cluster_count;
        }
        for (uint32_t i = 0; i < range.cluster_count; ++i) {
            frame->candidates.push_back({instance, (range.first_cluster + i) | raster_flags});
        }
    }
    if (frame_id == 73 && options.cpu_instance_frustum && ProfileSession::instance().generation()) {
        auto& profile = ProfileSession::instance();
        profile.set_metadata("cluster_cpu_frustum", use_cpu_frustum ? "enabled" : "unavailable");
        profile.set_metadata("cluster_cpu_frustum_frame_73_instances", std::to_string(frame->models.size()));
        profile.set_metadata("cluster_cpu_frustum_frame_73_rejected_instances", std::to_string(cpu_rejected_instances));
        profile.set_metadata("cluster_cpu_frustum_frame_73_rejected_candidates", std::to_string(cpu_rejected_candidates));
    }
    const auto declare = [&](BufferIndex slot, const char* name, RHIBufferInfo info) {
        frame->buffers[slot] = {info, graph.create_buffer(name).import(info, RESOURCE_STATE_COMMON).finish()};
    };
    declare(view_buffer, "ClusterView", {.size = sizeof(ViewData), .memory_usage = MEMORY_USAGE_CPU_TO_GPU, .type = RESOURCE_TYPE_UNIFORM_BUFFER});
    declare(candidate_buffer, "ClusterCandidates", {.size = sizeof(Candidate) * frame->candidates.size(), .stride = sizeof(Candidate), .memory_usage = MEMORY_USAGE_CPU_TO_GPU, .type = RESOURCE_TYPE_BUFFER});
    declare(model_buffer, "ClusterInstances", {.size = sizeof(Mat4) * frame->models.size(), .stride = sizeof(Mat4), .memory_usage = MEMORY_USAGE_CPU_TO_GPU, .type = RESOURCE_TYPE_BUFFER});
    declare(previous_model_buffer, "ClusterPreviousInstances", frame->buffers[model_buffer].info);
    if (gbuffer) {
        declare(material_instance_buffer, "ClusterMaterialInstances", {
            .size = sizeof(ClusterMaterialInstance) * frame->material_instances.size(), .stride = sizeof(ClusterMaterialInstance),
            .memory_usage = MEMORY_USAGE_CPU_TO_GPU, .type = RESOURCE_TYPE_BUFFER});
        declare(material_buffer, "ClusterMaterials", {.size = sizeof(GpuSceneMaterial) * frame->materials.size(),
            .stride = sizeof(GpuSceneMaterial), .memory_usage = MEMORY_USAGE_CPU_TO_GPU, .type = RESOURCE_TYPE_BUFFER});
        const uint32_t stride = use_packed_vertices ? sizeof(PackedClusterMaterialVertex) : sizeof(ClusterMaterialVertex);
        declare(material_vertex_buffer, use_packed_vertices ? "ClusterPackedMaterialVertices" : "ClusterMaterialVertices", {
            .size = uint64_t(stride) * geometry_->positions.size(), .stride = stride,
            .memory_usage = MEMORY_USAGE_GPU_ONLY, .type = RESOURCE_TYPE_BUFFER});
    }
    const auto history_info = get_hi_z_texture_info(extent);
    frame->previous_hi_z = graph.create_texture("ClusterPreviousHiZ").import(history_info, RESOURCE_STATE_COMMON).finish();
    frame->next_hi_z = graph.create_texture("ClusterHistoryHiZ").import(history_info, RESOURCE_STATE_COMMON).finish();
    if (!graph.set_texture_final_state(frame->previous_hi_z, RESOURCE_STATE_COMMON) ||
        !graph.set_texture_final_state(frame->next_hi_z, RESOURCE_STATE_COMMON)) return nullptr;
    if (use_vrs) {
        frame->vrs_rates = graph.create_texture("ClusterVrsRates").import(vrs_rate_info(extent), RESOURCE_STATE_COMMON).finish();
        if (!graph.set_texture_final_state(frame->vrs_rates, RESOURCE_STATE_COMMON)) return nullptr;
    }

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
    const auto states = graph.create_buffer("ClusterVisibilityStates").size(uint64_t(candidate_count) * sizeof(uint32_t))
        .stride(sizeof(uint32_t)).allow_read_write().finish();
    const auto raster_bin_keys = graph.create_buffer("ClusterRasterBinKeys")
        .size(uint64_t(candidate_count) * sizeof(uint32_t)).stride(sizeof(uint32_t)).allow_read_write().finish();

    struct ClusterWork {
        RDGBufferHandle list;
        RDGBufferHandle dispatch;
    };
    const auto create_work = [&](const char* phase) {
        const auto list = graph.create_buffer(std::string("ClusterCullWork") + phase)
            .size(uint64_t(candidate_count + 1) * sizeof(uint32_t)).stride(sizeof(uint32_t)).allow_read_write().finish();
        const auto dispatch = graph.create_buffer(std::string("ClusterCullDispatch") + phase)
            .size(dispatch_args_size).allow_read_write().allow_indirect().finish();
        return ClusterWork{list, dispatch};
    };
    const auto main = create_work("Main");
    const auto deferred = create_work("Deferred");
    const auto post_counts = graph.create_buffer("ClusterPostRasterCounts")
        .size(3 * sizeof(uint32_t)).stride(sizeof(uint32_t)).allow_read_write().finish();
    const auto main_bins = graph.create_buffer("ClusterRasterBinCursorsMain")
        .size((max_binned_hardware_draws + 2) * sizeof(uint32_t)).stride(sizeof(uint32_t)).allow_read_write().finish();
    auto reset_work = graph.create_compute_pass("ClusterResetCullWork").root_signature(reset_cluster_cull_work_.root)
        .read(0, 0, 0, buffer(view_buffer))
        .read_write(0, 15, 0, main.list).read_write(0, 16, 0, deferred.list)
        .read_write(0, 17, 0, post_counts).read_write(0, 21, 0, main_bins);
    record_dispatch(reset_work, reset_cluster_cull_work_.pipeline, {1, 1});

    const uint32_t clear_pairs = (extent.width * extent.height + 1) / 2;
    const auto clear_groups = dispatch_shape((clear_pairs + cluster_threads - 1) / cluster_threads);
    auto clear = graph.create_compute_pass("ClusterClearVisibility").root_signature(clear_.root)
        .read(0, 0, 0, buffer(view_buffer)).read_write(0, 0, 0, visibility);
    record_dispatch(clear, clear_.pipeline, clear_groups);

    const auto& classifier = use_cpu_frustum ? cpu_classifier : lod_enabled ? classify_lod_ : classify_;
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
    const auto cluster_groups = dispatch_shape((candidate_count + cluster_threads - 1) / cluster_threads);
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
        bool binned;
    };
    const auto create_raster_work = [&](const char* phase, bool binned) {
        const auto create_ranges = [&](const char* name, uint32_t count, bool instance_stream = false) {
            constexpr uint32_t stride = 2 * sizeof(uint32_t);
            auto ranges = graph.create_buffer(std::string(name) + phase)
                .size(uint64_t(std::max(1u, count)) * stride).stride(stride).allow_read_write();
            if (instance_stream) ranges.allow_vertex_buffer();
            return ranges.finish();
        };
        const auto draw_bytes = binned ? binned_draw_count_offset + sizeof(uint32_t) : 2 * sizeof(RHIIndirectCommand);
        const auto dispatch_bytes = std::string_view(phase) == "Post" ? 5 * dispatch_args_size : dispatch_args_size;
        return RasterWork{
            create_ranges("ClusterSoftwareRanges", candidate_count),
            create_ranges("ClusterHardwareRanges", candidate_count, binned),
            create_ranges("ClusterMaskedRanges", masked_candidate_count),
            graph.create_buffer(std::string("ClusterSoftwareDispatch") + phase)
                .size(dispatch_bytes).allow_read_write().allow_indirect().finish(),
            graph.create_buffer(std::string("ClusterHardwareDraw") + phase)
                .size(draw_bytes).allow_read_write().allow_indirect().finish(), binned};
    };
    const auto bind_material_geometry = [&](auto& pass) {
        pass.read(0, use_packed_vertices ? 32 : 25, 0, buffer(material_vertex_buffer), 0, 0, RESOURCE_TYPE_BUFFER)
            .read(0, 26, 0, buffer(material_instance_buffer), 0, 0, RESOURCE_TYPE_BUFFER)
            .read(0, 27, 0, buffer(material_buffer), 0, 0, RESOURCE_TYPE_BUFFER);
    };
    const auto rasterize = [&](const char* phase, const RasterWork& work, RDGBufferHandle counts, AttachmentLoadOp depth_load) {
        const auto draw_hardware = [&](const char* name, const Graphics& program, RDGBufferHandle ranges, bool masked) {
            const bool binned = work.binned && !masked;
            const uint32_t offset = masked ? (work.binned ? binned_masked_draw_offset : masked_draw_offset) : 0;
            auto hardware = graph.create_render_pass(std::string(name) + phase)
                .root_signature(program.root)
                .depth_stencil(hardware_depth, masked ? ATTACHMENT_LOAD_OP_LOAD : depth_load,
                    ATTACHMENT_STORE_OP_STORE, 1.0f, 0, {}, masked)
                .read_write(0, 0, 0, visibility);
            if (binned) {
                hardware.indirect_read(work.hardware_draw, 0, binned_draw_count_offset + sizeof(uint32_t)).vertex_read(ranges);
            } else {
                hardware.indirect_read(work.hardware_draw, offset, sizeof(RHIIndirectCommand)).read(0, 23, 0, ranges, 0, 0, RESOURCE_TYPE_BUFFER);
            }
            bind_geometry(hardware);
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
            hardware.execute([pipeline = program.pipeline, hardware_draw = work.hardware_draw, ranges, extent, offset, sampler, binned](RDGPassContext ctx) {
                ctx.command->set_viewport({0, 0}, {extent.width, extent.height});
                ctx.command->set_scissor({0, 0}, {extent.width, extent.height});
                ctx.command->set_graphics_pipeline(pipeline);
                if (sampler) ctx.descriptors[0]->write_sampler(0, sampler);
                ctx.command->bind_descriptor_set(ctx.descriptors[0]);
                const auto arguments = ctx.builder->resolve(hardware_draw);
                if (binned) {
                    ctx.command->bind_vertex_buffer(ctx.builder->resolve(ranges), 0, 0);
                    ctx.command->draw_indirect({.arguments = arguments, .max_draw_count = max_binned_hardware_draws,
                        .count_buffer = arguments, .count_offset = binned_draw_count_offset});
                } else {
                    ctx.command->draw_indirect(arguments, offset, 1);
                }
            }).finish();
        };
        const auto& opaque_program = work.binned ? binned_hardware : gbuffer ? hardware_backface_cull_ : hardware_;
        draw_hardware("ClusterHardwareRaster", opaque_program, work.hardware_ranges, false);
        if (masked_candidate_count) {
            const auto& masked_program = use_packed_vertices ? hardware_masked_packed_ : hardware_masked_;
            draw_hardware("ClusterHardwareMaskedRaster", masked_program, work.masked_ranges, true);
        }

        auto software = graph.create_compute_pass(std::string("ClusterSoftwareRaster") + phase)
            .root_signature(software_range_.root)
            .read(0, 23, 0, work.software_ranges, 0, 0, RESOURCE_TYPE_BUFFER)
            .read(0, 24, 0, counts, 0, 0, RESOURCE_TYPE_BUFFER).read_write(0, 0, 0, visibility);
        bind_geometry(software);
        record_indirect_dispatch(software, software_range_.pipeline, work.software_dispatch);
    };

    const auto main_raster = create_raster_work("Main", use_triangle_bins);
    auto count = graph.create_compute_pass("ClusterCountRasterRangesMain")
        .root_signature(count_raster_ranges_.root)
        .read(0, 19, 0, main.list, 0, 0, RESOURCE_TYPE_BUFFER)
        .read(0, 22, 0, raster_bin_keys, 0, 0, RESOURCE_TYPE_BUFFER).read_write(0, 21, 0, main_bins);
    record_indirect_dispatch(count, count_raster_ranges_.pipeline, main.dispatch);
    auto reserve = graph.create_compute_pass("ClusterReserveRasterRangesMain")
        .root_signature(reserve_raster_ranges_.root).read(0, 0, 0, buffer(view_buffer)).read_write(0, 21, 0, main_bins)
        .read_write(0, 14, 0, main_raster.software_dispatch).read_write(0, 4, 0, main_raster.hardware_draw);
    record_dispatch(reserve, reserve_raster_ranges_.pipeline, {1, 1});
    auto scatter = graph.create_compute_pass("ClusterScatterRasterRangesMain")
        .root_signature(scatter_raster_ranges_.root)
        .read(0, 0, 0, buffer(cluster_buffer), 0, 0, RESOURCE_TYPE_BUFFER)
        .read(0, 1, 0, buffer(candidate_buffer), 0, 0, RESOURCE_TYPE_BUFFER)
        .read(0, 19, 0, main.list, 0, 0, RESOURCE_TYPE_BUFFER)
        .read(0, 22, 0, raster_bin_keys, 0, 0, RESOURCE_TYPE_BUFFER)
        .read_write(0, 21, 0, main_bins).read_write(0, 22, 0, main_raster.software_ranges)
        .read_write(0, 23, 0, main_raster.hardware_ranges).read_write(0, 24, 0, main_raster.masked_ranges);
    record_indirect_dispatch(scatter, scatter_raster_ranges_.pipeline, main.dispatch);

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

    rasterize("Main", main_raster, main_bins, ATTACHMENT_LOAD_OP_CLEAR);
    const auto pyramid = frame->next_hi_z;
    if (auto next_node = graph.get_blackboard().texture("ClusterHistoryHiZ")) {
        graph.get_blackboard().alias_texture("ClusterMainHiZ", next_node);
    }
    build_pyramid("ClusterMainHiZ", pyramid);

    const auto post_raster = create_raster_work("Post", false);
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

    const auto for_each_material_texture = [&](auto declare_sampled) {
        const auto fallbacks = GBufferPass::fallback_textures(*EngineContext::render_system());
        std::unordered_set<const RHITexture*> sampled;
        for (const auto& material : frame->materials) {
            for (size_t slot = 0; slot < material->textures.size(); ++slot) {
                const auto& texture = material->textures[slot] ? material->textures[slot] : fallbacks[slot];
                if (sampled.insert(texture.get()).second) declare_sampled(texture);
            }
        }
    };
    const auto& material_resolve = use_packed_vertices ? resolve_packed_material_ : resolve_material_;
    const auto& resolve = use_vrs ? vrs_program : gbuffer ? material_resolve : resolve_;
    const char* resolve_name = use_vrs ? "ClusterShadeVrsGBuffer" : gbuffer ? "ClusterResolveGBuffer" : "ClusterResolveColors";
    auto resolve_pass = graph.create_render_pass(resolve_name).root_signature(resolve.root)
        .read(0, 6, 0, visibility, 0, 0, RESOURCE_TYPE_BUFFER);
    if (gbuffer) *gbuffer = GBufferPass::create_targets(graph, extent, depth, use_vrs);
    if (gbuffer) {
        if (use_vrs) {
            resolve_pass.depth_stencil(depth, ATTACHMENT_LOAD_OP_CLEAR, ATTACHMENT_STORE_OP_STORE, 1.0f)
                .read(0, 31, 0, frame->vrs_rates)
                .read_write(0, 0, 0, gbuffer->albedo_ao).read_write(0, 1, 0, gbuffer->normal_roughness)
                .read_write(0, 2, 0, gbuffer->material_emission);
        } else {
            GBufferPass::bind_targets(resolve_pass, *gbuffer, ATTACHMENT_LOAD_OP_CLEAR);
        }
        bind_geometry(resolve_pass);
        bind_material_geometry(resolve_pass);
        for_each_material_texture([&](const RHITextureRef& texture) { resolve_pass.sample(texture); });
    } else {
        resolve_pass.read(0, 0, 0, buffer(view_buffer)).read(0, 1, 0, buffer(candidate_buffer), 0, 0, RESOURCE_TYPE_BUFFER)
            .color(0, color, ATTACHMENT_LOAD_OP_CLEAR, ATTACHMENT_STORE_OP_STORE, {0, 0, 0, 1})
            .depth_stencil(depth, ATTACHMENT_LOAD_OP_CLEAR, ATTACHMENT_STORE_OP_STORE, 1, 0);
    }
    const auto sampler = gbuffer ? material_sampler_ : nullptr;
    resolve_pass.execute([pipeline = resolve.pipeline, sampler, extent](RDGPassContext ctx) {
        ctx.command->set_viewport({0, 0}, {extent.width, extent.height});
        ctx.command->set_scissor({0, 0}, {extent.width, extent.height});
        ctx.command->set_graphics_pipeline(pipeline);
        const auto& descriptors = ctx.descriptors[0];
        if (sampler) descriptors->write_sampler(0, sampler);
        ctx.command->bind_descriptor_set(descriptors);
        ctx.command->draw(3, 1, 0, 0);
    }).finish();
    if (use_vrs) {
        const Extent2D tiles{(extent.width + vrs_tile_edge - 1) / vrs_tile_edge,
            (extent.height + vrs_tile_edge - 1) / vrs_tile_edge};
        auto rates = graph.create_compute_pass("ClusterClassifyVrsRates").root_signature(classify_vrs_rates_.root).never_cull()
            .read(0, 0, 0, buffer(view_buffer)).read(0, 6, 0, visibility, 0, 0, RESOURCE_TYPE_BUFFER)
            .read(0, 28, 0, gbuffer->albedo_ao).read(0, 29, 0, gbuffer->normal_roughness)
            .read(0, 30, 0, gbuffer->material_emission).read_write(0, 3, 0, frame->vrs_rates);
        rates.execute([pipeline = classify_vrs_rates_.pipeline, frame, tiles](RDGPassContext ctx) {
            if (!frame->classify_vrs_rates) return;
            ctx.command->set_compute_pipeline(pipeline);
            ctx.command->bind_descriptor_set(ctx.descriptors[0]);
            ctx.command->dispatch(tiles.width, tiles.height, 1);
        }).finish();
    }
    build_pyramid("ClusterHistoryHiZ", frame->next_hi_z, post_raster.software_dispatch);
    return frame;
}

bool GpuClusterPass::prepare(GpuClusterFrame& frame, RDGBuilder& graph, uint32_t frame_slot) {
    const auto backend = EngineContext::rhi();
    if (!backend) return false;
    auto& geometry = *frame.geometry;
    if (!geometry.gpu_buffers.front()) {
        const void* material_vertices = geometry.packed_material_vertices.empty() ?
            static_cast<const void*>(geometry.material_vertices.data()) : geometry.packed_material_vertices.data();
        const std::array<const void*, geometry_buffer_count> data{geometry.clusters.data(), geometry.positions.data(),
            geometry.vertices.data(), geometry.triangles.data(), geometry.lod.data(), material_vertices};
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
        if (buffer && !graph.bind_external_buffer(frame.buffers[cluster_buffer + i].handle, buffer)) return false;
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
    if (!graph.bind_external_texture(frame.previous_hi_z, history_textures_[history_read_index_]) ||
        !graph.bind_external_texture(frame.next_hi_z, history_textures_[history_read_index_ ^ 1])) return false;
    frame.view.use_history = frame.frame_id && *frame.frame_id != 0 && history_frame_id_ == *frame.frame_id - 1;
    if (frame.vrs_rates.id() != UINT32_MAX) {
        const auto info = vrs_rate_info(frame.view.extent);
        if (!vrs_rates_ || vrs_rates_->get_info().extent != info.extent) {
            vrs_rates_ = backend->create_texture(info);
            vrs_history_.reset();
        }
        if (!vrs_rates_ || !graph.bind_external_texture(frame.vrs_rates, vrs_rates_)) return false;
        bool matches_previous = false;
        if (frame.view.use_history && vrs_history_) {
            const auto& previous = *vrs_history_;
            const auto identical = [](const auto& a, const auto& b) { return std::memcmp(&a, &b, sizeof(a)) == 0; };
            matches_previous = previous.geometry.lock() == frame.geometry &&
                identical(previous.view_projection, frame.view.view_projection) &&
                previous.lod_pixel_error == frame.view.lod_pixel_error &&
                previous.software_edge_limit == frame.view.software_edge_limit &&
                previous.raster_flags == frame.view.raster_flags &&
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
        if (!buffer || !graph.bind_external_buffer(binding.handle, buffer)) return false;
        if (i == material_buffer) {
            if (!upload_gpu_materials(frame.materials, indexed_textures_, buffer)) return false;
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
    // The next frame reads this texture after the submitted write on Graphics.
    history_read_index_ ^= 1;
    history_frame_id_ = frame.frame_id;
    history_view_projection_ = frame.view.view_projection;
    history_models_.clear();
    history_models_.reserve(frame.object_ids.size());
    for (size_t i = 0; i < frame.object_ids.size(); ++i) {
        if (frame.object_ids[i]) history_models_.emplace(frame.object_ids[i], frame.models[i]);
    }
    if (frame.vrs_rates == RDGTextureHandle(UINT32_MAX)) {
        vrs_history_.reset();
    } else if (!frame.view.use_vrs_history) {
        vrs_history_ = std::make_shared<GpuClusterVrsHistory>(GpuClusterVrsHistory{
            frame.geometry, frame.view.view_projection, frame.view.lod_pixel_error, frame.view.software_edge_limit, frame.view.raster_flags,
            frame.models, frame.object_ids,
            frame.vrs_instance_sources, frame.material_instances, frame.materials,
            frame.classify_vrs_rates, frame.vrs_unstable_streak});
    }
}

}
