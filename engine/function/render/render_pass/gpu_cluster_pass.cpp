#include "gpu_cluster_pass.h"
#include "hi_z_pyramid.h"
#include "engine/function/render/render_resource/mesh_clusters.h"
#include "engine/function/render/render_resource/shader_utils.h"
#include "engine/main/engine_context.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <unordered_map>

namespace render {
namespace {

constexpr uint32_t max_groups_x = 65535;
constexpr uint32_t cluster_threads = 64;
constexpr uint32_t dispatch_args_size = 3 * sizeof(uint32_t);
constexpr uint32_t max_candidates = (1u << 25) - 1;
constexpr uint32_t hardware_sort_buckets = 20 * 4;

struct ViewData {
    Mat4 view_projection;
    Mat4 previous_view_projection = Mat4::Zero();
    Extent2D extent;
    uint32_t candidate_count;
    uint32_t software_edge_limit;
    uint32_t use_history = 0;
    float lod_pixel_error;
    uint32_t padding[2]{};
};
static_assert(sizeof(ViewData) == 160);

struct Candidate { uint32_t instance, cluster; };
static_assert(sizeof(Candidate) == 8);

struct ClusterSourceRange { uint32_t first_cluster, cluster_count; };

struct BufferBinding {
    RHIBufferInfo info;
    RDGBufferHandle handle{UINT32_MAX};
};

enum BufferIndex {
    view_buffer, candidate_buffer, model_buffer, previous_model_buffer,
    cluster_buffer, position_buffer, vertex_buffer, triangle_buffer, lod_buffer, buffer_count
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
    std::array<RHIBufferRef, geometry_buffer_count> gpu_buffers;
};

struct GpuClusterFrame {
    std::shared_ptr<GpuClusterGeometry> geometry;
    ViewData view;
    std::vector<Candidate> candidates;
    std::vector<Mat4> models;
    std::vector<uint32_t> object_ids;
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
        !compute(unpack_depth_, "cluster_raster", "UnpackDepthCS") ||
        !compute(hi_z_, "hi_z", "ReduceHiZCS") ||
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

    const auto graphics = [&](Graphics& pass, const RHIShaderRef& vertex, const char* entry, RHIGraphicsPipelineInfo info) {
        auto fragment = shader("cluster_raster", entry, SHADER_FREQUENCY_FRAGMENT);
        if (!vertex || !fragment) return false;
        RHIRootSignatureInfo layout;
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
    return graphics(resolve_, resolve_vertex, "ResolvePS", info);
}

std::shared_ptr<GpuClusterFrame> GpuClusterPass::build(RDGBuilder& graph, std::span<const DrawBatch> batches,
    const Mat4& view_projection, RDGTextureHandle color, RDGTextureHandle depth, Extent2D extent,
    GpuClusterRasterOptions options, std::optional<uint64_t> frame_id) {
    const auto pixel_bytes = uint64_t(extent.width) * extent.height * 8;
    if (!is_ready() || !extent.width || !extent.height || pixel_bytes > UINT32_MAX ||
        !options.software_edge_limit || options.software_edge_limit > 64 ||
        !std::isfinite(options.lod_pixel_error) || options.lod_pixel_error < 0.0f) return nullptr;

    std::unordered_map<const MeshClusterGeometry*, uint32_t> source_indices;
    std::vector<std::shared_ptr<const MeshClusterGeometry>> sources;
    for (const auto& batch : batches) {
        const auto& source = batch.cluster_geometry;
        if (!source || source->clusters.empty()) continue;
        if (source_indices.try_emplace(source.get(), uint32_t(sources.size())).second) sources.push_back(source);
    }
    if (sources.empty()) return nullptr;
    const bool lod_enabled = options.lod_pixel_error > 0.0f && std::ranges::any_of(sources, [](const auto& source) {
        return source->cluster_lod.has_value();
    });

    if (!geometry_ || geometry_->sources != sources || (!geometry_->lod.empty()) != lod_enabled) {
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
        }
        geometry_ = std::move(geometry);
    }

    uint32_t candidate_count = 0;
    for (const auto& batch : batches) {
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
        .software_edge_limit = options.software_edge_limit, .lod_pixel_error = options.lod_pixel_error};
    frame->frame_id = frame_id;
    frame->candidates.reserve(candidate_count);
    frame->models.reserve(batches.size());
    frame->object_ids.reserve(batches.size());
    for (const auto& batch : batches) {
        const auto source = source_indices.find(batch.cluster_geometry.get());
        if (source == source_indices.end()) continue;
        const auto& range = geometry_->ranges[source->second];
        const auto instance = uint32_t(frame->models.size());
        frame->models.push_back(batch.model_matrix);
        frame->object_ids.push_back(batch.object_id);
        for (uint32_t i = 0; i < range.cluster_count; ++i) frame->candidates.push_back({instance, range.first_cluster + i});
    }
    const auto declare = [&](BufferIndex slot, const char* name, RHIBufferInfo info) {
        frame->buffers[slot] = {info, graph.create_buffer(name).import(info, RESOURCE_STATE_COMMON).finish()};
    };
    declare(view_buffer, "ClusterView", {.size = sizeof(ViewData), .memory_usage = MEMORY_USAGE_CPU_TO_GPU, .type = RESOURCE_TYPE_UNIFORM_BUFFER});
    declare(candidate_buffer, "ClusterCandidates", {.size = sizeof(Candidate) * frame->candidates.size(), .stride = sizeof(Candidate), .memory_usage = MEMORY_USAGE_CPU_TO_GPU, .type = RESOURCE_TYPE_BUFFER});
    declare(model_buffer, "ClusterInstances", {.size = sizeof(Mat4) * frame->models.size(), .stride = sizeof(Mat4), .memory_usage = MEMORY_USAGE_CPU_TO_GPU, .type = RESOURCE_TYPE_BUFFER});
    declare(previous_model_buffer, "ClusterPreviousInstances", frame->buffers[model_buffer].info);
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
        .size(2 * sizeof(uint32_t)).stride(sizeof(uint32_t)).allow_read_write().finish();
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
        RDGBufferHandle software_ranges, hardware_ranges;
        RDGBufferHandle software_dispatch, hardware_draw;
    };
    const auto create_raster_work = [&](const char* phase) {
        const auto create_ranges = [&](const char* name) {
            constexpr uint32_t stride = 2 * sizeof(uint32_t);
            return graph.create_buffer(std::string(name) + phase)
                .size(uint64_t(candidate_count) * stride).stride(stride).allow_read_write().finish();
        };
        return RasterWork{
            create_ranges("ClusterSoftwareRanges"),
            create_ranges("ClusterHardwareRanges"),
            graph.create_buffer(std::string("ClusterSoftwareDispatch") + phase)
                .size(dispatch_args_size).allow_read_write().allow_indirect().finish(),
            graph.create_buffer(std::string("ClusterHardwareDraw") + phase)
                .size(sizeof(RHIIndirectCommand)).allow_read_write().allow_indirect().finish()};
    };
    const auto rasterize = [&](const char* phase, const RasterWork& work, RDGBufferHandle counts, AttachmentLoadOp depth_load) {
        auto hardware = graph.create_render_pass(std::string("ClusterHardwareRaster") + phase)
            .root_signature(hardware_.root).indirect_read(work.hardware_draw)
            .read(0, 23, 0, work.hardware_ranges, 0, 0, RESOURCE_TYPE_BUFFER)
            .depth_stencil(hardware_depth, depth_load, ATTACHMENT_STORE_OP_STORE, 1.0f)
            .read_write(0, 0, 0, visibility);
        bind_geometry(hardware);
        hardware.execute([pipeline = hardware_.pipeline, hardware_draw = work.hardware_draw, extent](RDGPassContext ctx) {
            ctx.command->set_viewport({0, 0}, {extent.width, extent.height});
            ctx.command->set_scissor({0, 0}, {extent.width, extent.height});
            ctx.command->set_graphics_pipeline(pipeline);
            ctx.command->bind_descriptor_set(ctx.descriptors[0]);
            ctx.command->draw_indirect(ctx.builder->resolve(hardware_draw), 0, 1);
        }).finish();

        auto software = graph.create_compute_pass(std::string("ClusterSoftwareRaster") + phase)
            .root_signature(software_range_.root)
            .read(0, 23, 0, work.software_ranges, 0, 0, RESOURCE_TYPE_BUFFER)
            .read(0, 24, 0, counts, 0, 0, RESOURCE_TYPE_BUFFER).read_write(0, 0, 0, visibility);
        bind_geometry(software);
        record_indirect_dispatch(software, software_range_.pipeline, work.software_dispatch);
    };

    const auto main_raster = create_raster_work("Main");
    const auto main_bins = graph.create_buffer("ClusterRasterBinCursorsMain")
        .size((hardware_sort_buckets + 1) * sizeof(uint32_t)).stride(sizeof(uint32_t)).allow_read_write().finish();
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
        .read_write(0, 23, 0, main_raster.hardware_ranges);
    record_indirect_dispatch(scatter, scatter_raster_ranges_.pipeline, main.dispatch);

    rasterize("Main", main_raster, main_bins, ATTACHMENT_LOAD_OP_CLEAR);
    const auto main_depth = graph.create_texture("ClusterMainDepth").extent({extent.width, extent.height, 1})
        .format(FORMAT_R32_SFLOAT).mip_levels(1).allow_read_write().finish();
    auto unpack = graph.create_compute_pass("ClusterUnpackMainDepth").root_signature(unpack_depth_.root)
        .read(0, 0, 0, buffer(view_buffer)).read(0, 6, 0, visibility, 0, 0, RESOURCE_TYPE_BUFFER)
        .read_write(0, 2, 0, main_depth);
    record_dispatch(unpack, unpack_depth_.pipeline, pixels);
    const auto pyramid = build_hi_z_pyramid(graph, main_depth, extent, TEXTURE_ASPECT_COLOR, hi_z_.root, hi_z_.pipeline,
        "ClusterMainHiZ");

    const auto post_raster = create_raster_work("Post");
    auto cull = graph.create_compute_pass("ClusterCullDeferredPost").root_signature(cull_deferred_clusters_.root)
        .read(0, 0, 0, buffer(view_buffer)).read(0, 7, 0, pyramid)
        .read(0, 0, 0, buffer(cluster_buffer), 0, 0, RESOURCE_TYPE_BUFFER)
        .read(0, 1, 0, buffer(candidate_buffer), 0, 0, RESOURCE_TYPE_BUFFER)
        .read(0, 2, 0, buffer(model_buffer), 0, 0, RESOURCE_TYPE_BUFFER)
        .read(0, 21, 0, deferred.list, 0, 0, RESOURCE_TYPE_BUFFER)
        .read(0, 22, 0, raster_bin_keys, 0, 0, RESOURCE_TYPE_BUFFER)
        .read_write(0, 1, 0, states).read_write(0, 21, 0, post_counts)
        .read_write(0, 22, 0, post_raster.software_ranges).read_write(0, 23, 0, post_raster.hardware_ranges);
    record_indirect_dispatch(cull, cull_deferred_clusters_.pipeline, deferred.dispatch);

    auto post_dispatch = graph.create_compute_pass("ClusterBuildRasterDispatchPost").root_signature(build_post_raster_dispatch_.root)
        .read(0, 24, 0, post_counts, 0, 0, RESOURCE_TYPE_BUFFER)
        .read_write(0, 14, 0, post_raster.software_dispatch).read_write(0, 4, 0, post_raster.hardware_draw);
    record_dispatch(post_dispatch, build_post_raster_dispatch_.pipeline, {1, 1});
    rasterize("Post", post_raster, post_counts, ATTACHMENT_LOAD_OP_LOAD);

    auto resolve_pass = graph.create_render_pass("ClusterResolveColors").root_signature(resolve_.root)
        .read(0, 0, 0, buffer(view_buffer)).read(0, 1, 0, buffer(candidate_buffer), 0, 0, RESOURCE_TYPE_BUFFER)
        .read(0, 6, 0, visibility, 0, 0, RESOURCE_TYPE_BUFFER)
        .color(0, color, ATTACHMENT_LOAD_OP_CLEAR, ATTACHMENT_STORE_OP_STORE, {0, 0, 0, 1})
        .depth_stencil(depth, ATTACHMENT_LOAD_OP_CLEAR, ATTACHMENT_STORE_OP_STORE, 1, 0);
    resolve_pass.execute([pipeline = resolve_.pipeline, extent](RDGPassContext ctx) {
        ctx.command->set_viewport({0, 0}, {extent.width, extent.height});
        ctx.command->set_scissor({0, 0}, {extent.width, extent.height});
        ctx.command->set_graphics_pipeline(pipeline);
        ctx.command->bind_descriptor_set(ctx.descriptors[0]);
        ctx.command->draw(3, 1, 0, 0);
    }).finish();
    build_hi_z_pyramid(graph, depth, extent, TEXTURE_ASPECT_DEPTH, hi_z_.root, hi_z_.pipeline,
        "ClusterHistoryHiZ", frame->next_hi_z);
    return frame;
}

bool GpuClusterPass::prepare(GpuClusterFrame& frame, RDGBuilder& graph, uint32_t frame_slot) {
    const auto backend = EngineContext::rhi();
    if (!backend) return false;
    auto& geometry = *frame.geometry;
    const size_t active_buffers = geometry.lod.empty() ? geometry_buffer_count - 1 : geometry_buffer_count;
    if (!geometry.gpu_buffers.front()) {
        const std::array<const void*, geometry_buffer_count> data{geometry.clusters.data(), geometry.positions.data(),
            geometry.vertices.data(), geometry.triangles.data(), geometry.lod.data()};
        std::array<RHIBufferRef, geometry_buffer_count> buffers;
        for (size_t i = 0; i < active_buffers; ++i) {
            buffers[i] = backend->create_static_buffer(frame.buffers[cluster_buffer + i].info, data[i]);
            if (!buffers[i]) return false;
        }
        geometry.gpu_buffers = std::move(buffers);
    }
    for (size_t i = 0; i < active_buffers; ++i) {
        if (!graph.bind_external_buffer(frame.buffers[cluster_buffer + i].handle, geometry.gpu_buffers[i])) return false;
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
    const std::array<const void*, 4> data{&frame.view, frame.candidates.data(), frame.models.data(), previous_models.data()};
    for (size_t i = 0; i < buffers.size(); ++i) {
        const auto& binding = frame.buffers[i];
        auto& buffer = buffers[i];
        if (!buffer || buffer->get_info().size < binding.info.size) buffer = backend->create_buffer(binding.info);
        auto* mapped = buffer ? buffer->map() : nullptr;
        if (!mapped) return false;
        std::memcpy(mapped, data[i], size_t(binding.info.size));
        buffer->unmap_written_range(0, binding.info.size);
        if (!graph.bind_external_buffer(binding.handle, buffer)) return false;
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
