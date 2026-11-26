#include "gpu_cluster_pass.h"
#include "draw_material.h"
#include "hi_z_pyramid.h"
#include "engine/function/render/render_resource/mesh_clusters.h"
#include "engine/function/render/render_resource/shader_utils.h"
#include "engine/function/render/render_system/gpu_scene.h"
#include "engine/function/render/render_system/render_system.h"
#include "engine/main/engine_context.h"
#include <algorithm>
#include <cmath>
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
constexpr uint32_t hardware_sort_buckets = 20 * 4;
constexpr uint32_t masked_draw_offset = sizeof(RHIIndirectCommand);

struct ViewData {
    Mat4 view_projection;
    Mat4 previous_view_projection = Mat4::Zero();
    Extent2D extent;
    uint32_t candidate_count;
    uint32_t software_edge_limit;
    uint32_t use_history = 0;
    float lod_pixel_error;
    uint32_t cull_backfaces = 0;
    uint32_t padding = 0;
};
static_assert(sizeof(ViewData) == 160);

struct Candidate { uint32_t instance, cluster; };
static_assert(sizeof(Candidate) == 8);

struct ClusterMaterialInstance {
    Mat4 inverse_model;
    uint32_t material_index;
    uint32_t padding[3]{};
};
static_assert(sizeof(ClusterMaterialInstance) == 80);

struct ClusterSourceRange { uint32_t first_cluster, cluster_count; };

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
    RDGBufferHandle arguments) {
    pass.indirect_read(arguments, 0, dispatch_args_size).execute([pipeline, arguments](RDGPassContext ctx) {
        ctx.command->set_compute_pipeline(pipeline);
        ctx.command->bind_descriptor_set(ctx.descriptors[0]);
        ctx.command->dispatch_indirect(ctx.builder->resolve(arguments), 0);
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
        !compute(visibility_hi_z_, "cluster_hi_z", "ReduceVisibilityHiZCS") ||
        !compute(visibility_hi_z_batch_, "cluster_hi_z", "ReduceVisibilityHiZ4CS") ||
        !compute(hi_z_, "hi_z", "ReduceHiZCS") ||
        !compute(hi_z_batch_, "hi_z", "ReduceHiZ4CS") ||
        !compute(classify_, "cluster_raster", "ClassifyCS") ||
        !compute(classify_lod_, "cluster_raster", "ClassifyLodCS") ||
        !compute(reset_cluster_cull_work_, "cluster_raster", "ResetClusterCullWorkCS") ||
        !compute(build_main_cluster_dispatch_, "cluster_raster", "BuildMainClusterDispatchCS") ||
        !compute(cull_deferred_clusters_, "cluster_raster", "CullDeferredClustersCS") ||
        !compute(build_post_raster_dispatch_, "cluster_raster", "BuildPostRasterDispatchCS") ||
        !compute(reset_raster_bins_, "cluster_raster", "ResetRasterBinsCS") ||
        !compute(count_raster_ranges_, "cluster_raster", "CountRasterRangesCS") ||
        !compute(reserve_raster_ranges_, "cluster_raster", "ReserveRasterRangesCS") ||
        !compute(scatter_raster_ranges_, "cluster_raster", "ScatterRasterRangesCS") ||
        !compute(software_range_, "cluster_raster", "RasterSoftwareRangeCS")) return false;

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

    if (!geometry_ || geometry_->sources != sources || (!geometry_->lod.empty()) != lod_enabled ||
        (!geometry_->material_vertices.empty()) != bool(gbuffer)) {
        auto geometry = std::make_shared<GpuClusterGeometry>();
        geometry->sources = std::move(sources);
        for (const auto& source : geometry->sources) {
            const auto* hierarchy = lod_enabled && source->cluster_lod ? &*source->cluster_lod : nullptr;
            const auto& table = hierarchy ? static_cast<const MeshClusterTable&>(*hierarchy) : *source;
            if (table.clusters.size() > max_candidates - geometry->clusters.size() ||
                source->positions.size() > UINT32_MAX - geometry->positions.size() ||
                table.vertex_indices.size() > UINT32_MAX - geometry->vertices.size() ||
                table.packed_triangles.size() > UINT32_MAX - geometry->triangles.size()) return nullptr;
            geometry->ranges.push_back({uint32_t(geometry->clusters.size()), uint32_t(table.clusters.size())});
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
            if (gbuffer) geometry->material_vertices.insert(geometry->material_vertices.end(),
                source->material_vertices.begin(), source->material_vertices.end());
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

    auto frame = std::make_shared<GpuClusterFrame>();
    frame->geometry = geometry_;
    frame->view = {.view_projection = view_projection, .extent = extent, .candidate_count = candidate_count,
        .software_edge_limit = options.software_edge_limit, .lod_pixel_error = options.lod_pixel_error,
        .cull_backfaces = uint32_t(bool(gbuffer))};
    frame->frame_id = frame_id;
    frame->candidates.reserve(candidate_count);
    frame->models.reserve(batches.size());
    frame->object_ids.reserve(batches.size());
    std::unordered_map<const DrawMaterial*, uint32_t> material_indices;
    uint32_t masked_candidate_count = 0;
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
        if (gbuffer) {
            const auto [entry, added] = material_indices.try_emplace(batch.material_snapshot.get(), uint32_t(frame->materials.size()));
            if (added) frame->materials.push_back(batch.material_snapshot);
            frame->material_instances.push_back({batch.inv_model_matrix, entry->second});
        }
        const uint32_t raster_flags = masked ? candidate_masked_raster : 0;
        for (uint32_t i = 0; i < range.cluster_count; ++i) {
            frame->candidates.push_back({instance, (range.first_cluster + i) | raster_flags});
        }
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
        declare(material_vertex_buffer, "ClusterMaterialVertices", {
            .size = sizeof(ClusterMaterialVertex) * geometry_->material_vertices.size(), .stride = sizeof(ClusterMaterialVertex),
            .memory_usage = MEMORY_USAGE_GPU_ONLY, .type = RESOURCE_TYPE_BUFFER});
    }
    const auto history_info = get_hi_z_texture_info(extent);
    frame->previous_hi_z = graph.create_texture("ClusterPreviousHiZ").import(history_info, RESOURCE_STATE_COMMON).finish();
    frame->next_hi_z = graph.create_texture("ClusterHistoryHiZ").import(history_info, RESOURCE_STATE_COMMON).finish();
    if (!graph.set_texture_final_state(frame->previous_hi_z, RESOURCE_STATE_COMMON) ||
        !graph.set_texture_final_state(frame->next_hi_z, RESOURCE_STATE_COMMON)) return nullptr;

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
    auto reset_work = graph.create_compute_pass("ClusterResetCullWork").root_signature(reset_cluster_cull_work_.root)
        .read_write(0, 15, 0, main.list).read_write(0, 16, 0, deferred.list).read_write(0, 21, 0, post_counts);
    record_dispatch(reset_work, reset_cluster_cull_work_.pipeline, {1, 1});

    const Extent2D pixels{(extent.width + 7) / 8, (extent.height + 7) / 8};
    auto clear = graph.create_compute_pass("ClusterClearVisibility").root_signature(clear_.root)
        .read(0, 0, 0, buffer(view_buffer)).read_write(0, 0, 0, visibility);
    record_dispatch(clear, clear_.pipeline, pixels);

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
    };
    const auto create_raster_work = [&](const char* phase) {
        const auto create_ranges = [&](const char* name, uint32_t count) {
            constexpr uint32_t stride = 2 * sizeof(uint32_t);
            return graph.create_buffer(std::string(name) + phase)
                .size(uint64_t(std::max(1u, count)) * stride).stride(stride).allow_read_write().finish();
        };
        return RasterWork{
            create_ranges("ClusterSoftwareRanges", candidate_count),
            create_ranges("ClusterHardwareRanges", candidate_count),
            create_ranges("ClusterMaskedRanges", masked_candidate_count),
            graph.create_buffer(std::string("ClusterSoftwareDispatch") + phase)
                .size(dispatch_args_size).allow_read_write().allow_indirect().finish(),
            graph.create_buffer(std::string("ClusterHardwareDraw") + phase)
                .size(2 * sizeof(RHIIndirectCommand)).allow_read_write().allow_indirect().finish()};
    };
    const auto bind_material_geometry = [&](auto& pass) {
        pass.read(0, 25, 0, buffer(material_vertex_buffer), 0, 0, RESOURCE_TYPE_BUFFER)
            .read(0, 26, 0, buffer(material_instance_buffer), 0, 0, RESOURCE_TYPE_BUFFER)
            .read(0, 27, 0, buffer(material_buffer), 0, 0, RESOURCE_TYPE_BUFFER);
    };
    const auto rasterize = [&](const char* phase, const RasterWork& work, RDGBufferHandle counts, AttachmentLoadOp depth_load) {
        const auto draw_hardware = [&](const char* name, const Graphics& program, RDGBufferHandle ranges, bool masked) {
            const uint32_t offset = masked ? masked_draw_offset : 0;
            auto hardware = graph.create_render_pass(std::string(name) + phase)
                .root_signature(program.root).indirect_read(work.hardware_draw, offset, sizeof(RHIIndirectCommand))
                .read(0, 23, 0, ranges, 0, 0, RESOURCE_TYPE_BUFFER)
                .depth_stencil(hardware_depth, masked ? ATTACHMENT_LOAD_OP_LOAD : depth_load,
                    ATTACHMENT_STORE_OP_STORE, 1.0f, 0, {}, masked)
                .read_write(0, 0, 0, visibility);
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
            hardware.execute([pipeline = program.pipeline, hardware_draw = work.hardware_draw, extent, offset, sampler](RDGPassContext ctx) {
                ctx.command->set_viewport({0, 0}, {extent.width, extent.height});
                ctx.command->set_scissor({0, 0}, {extent.width, extent.height});
                ctx.command->set_graphics_pipeline(pipeline);
                if (sampler) ctx.descriptors[0]->write_sampler(0, sampler);
                ctx.command->bind_descriptor_set(ctx.descriptors[0]);
                ctx.command->draw_indirect(ctx.builder->resolve(hardware_draw), offset, 1);
            }).finish();
        };
        draw_hardware("ClusterHardwareRaster", gbuffer ? hardware_backface_cull_ : hardware_, work.hardware_ranges, false);
        if (masked_candidate_count) draw_hardware("ClusterHardwareMaskedRaster", hardware_masked_, work.masked_ranges, true);

        auto software = graph.create_compute_pass(std::string("ClusterSoftwareRaster") + phase)
            .root_signature(software_range_.root)
            .read(0, 23, 0, work.software_ranges, 0, 0, RESOURCE_TYPE_BUFFER)
            .read(0, 24, 0, counts, 0, 0, RESOURCE_TYPE_BUFFER).read_write(0, 0, 0, visibility);
        bind_geometry(software);
        record_indirect_dispatch(software, software_range_.pipeline, work.software_dispatch);
    };

    const auto main_raster = create_raster_work("Main");
    const auto main_bins = graph.create_buffer("ClusterRasterBinCursorsMain")
        .size((hardware_sort_buckets + 2) * sizeof(uint32_t)).stride(sizeof(uint32_t)).allow_read_write().finish();
    auto reset = graph.create_compute_pass("ClusterResetRasterBinsMain")
        .root_signature(reset_raster_bins_.root).read_write(0, 21, 0, main_bins);
    record_dispatch(reset, reset_raster_bins_.pipeline, {1, 1});
    auto count = graph.create_compute_pass("ClusterCountRasterRangesMain")
        .root_signature(count_raster_ranges_.root)
        .read(0, 19, 0, main.list, 0, 0, RESOURCE_TYPE_BUFFER)
        .read(0, 22, 0, raster_bin_keys, 0, 0, RESOURCE_TYPE_BUFFER).read_write(0, 21, 0, main_bins);
    record_indirect_dispatch(count, count_raster_ranges_.pipeline, main.dispatch);
    auto reserve = graph.create_compute_pass("ClusterReserveRasterRangesMain")
        .root_signature(reserve_raster_ranges_.root).read_write(0, 21, 0, main_bins)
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

    const auto build_pyramid = [&](std::string_view name, RDGTextureHandle pyramid) {
        constexpr uint32_t batch_size = 4;
        const auto subresource = [](uint32_t mip) {
            return TextureSubresourceRange{.aspect = TEXTURE_ASPECT_COLOR, .base_mip_level = mip,
                .level_count = 1, .layer_count = 1};
        };
        for (uint32_t mip = 0; mip < history_info.mip_levels;) {
            const bool batched = history_info.mip_levels - mip >= batch_size;
            const uint32_t mip_count = batched ? batch_size : 1;
            const auto& program = mip == 0 ? (batched ? visibility_hi_z_batch_ : visibility_hi_z_)
                : (batched ? hi_z_batch_ : hi_z_);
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
            const uint32_t width = std::max(1u, history_info.extent.width >> mip);
            const uint32_t height = std::max(1u, history_info.extent.height >> mip);
            record_dispatch(pass, program.pipeline, {(width + 7) / 8, (height + 7) / 8});
            mip += mip_count;
        }
    };

    rasterize("Main", main_raster, main_bins, ATTACHMENT_LOAD_OP_CLEAR);
    const auto pyramid = graph.create_texture("ClusterMainHiZ").extent(history_info.extent)
        .format(history_info.format).mip_levels(history_info.mip_levels).allow_read_write().finish();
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
        .read(0, 24, 0, post_counts, 0, 0, RESOURCE_TYPE_BUFFER)
        .read_write(0, 14, 0, post_raster.software_dispatch).read_write(0, 4, 0, post_raster.hardware_draw);
    record_dispatch(post_dispatch, build_post_raster_dispatch_.pipeline, {1, 1});
    rasterize("Post", post_raster, post_counts, ATTACHMENT_LOAD_OP_LOAD);

    const auto& resolve = gbuffer ? resolve_material_ : resolve_;
    const char* resolve_name = gbuffer ? "ClusterResolveGBuffer" : "ClusterResolveColors";
    auto resolve_pass = graph.create_render_pass(resolve_name).root_signature(resolve.root)
        .read(0, 6, 0, visibility, 0, 0, RESOURCE_TYPE_BUFFER);
    if (gbuffer) {
        *gbuffer = GBufferPass::create_targets(graph, extent, depth);
        GBufferPass::bind_targets(resolve_pass, *gbuffer, ATTACHMENT_LOAD_OP_CLEAR);
        bind_geometry(resolve_pass);
        bind_material_geometry(resolve_pass);
        const auto fallbacks = GBufferPass::fallback_textures(*EngineContext::render_system());
        std::unordered_set<const RHITexture*> sampled;
        for (const auto& material : frame->materials) {
            for (size_t slot = 0; slot < material->textures.size(); ++slot) {
                const auto& texture = material->textures[slot] ? material->textures[slot] : fallbacks[slot];
                if (sampled.insert(texture.get()).second) resolve_pass.sample(texture);
            }
        }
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
    build_pyramid("ClusterHistoryHiZ", frame->next_hi_z);
    return frame;
}

bool GpuClusterPass::prepare(GpuClusterFrame& frame, RDGBuilder& graph, uint32_t frame_slot) {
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
}

}
