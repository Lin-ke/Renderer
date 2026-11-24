#include "gpu_cluster_pass.h"
#include "hi_z_pyramid.h"
#include "engine/function/render/render_resource/mesh_clusters.h"
#include "engine/function/render/render_resource/shader_utils.h"
#include "engine/main/engine_context.h"
#include <algorithm>
#include <cstring>
#include <unordered_map>

namespace render {
namespace {

constexpr uint32_t max_groups_x = 65535;
constexpr uint32_t cluster_threads = 64;
constexpr uint32_t max_candidates = (1u << 25) - 1;
constexpr uint32_t hardware_sort_buckets = 20 * 4;

struct ViewData {
    Mat4 view_projection;
    Extent2D extent;
    uint32_t candidate_count;
    uint32_t use_hi_z;
    uint32_t software_edge_limit;
    uint32_t use_history = 0;
    uint32_t use_legacy_seed = 0;
    uint32_t padding = 0;
    Mat4 previous_view_projection = Mat4::Zero();
};
static_assert(sizeof(ViewData) == 160);

struct Candidate { uint32_t instance, cluster; };
static_assert(sizeof(Candidate) == 8);

struct BufferBinding {
    RHIBufferInfo info;
    RDGBufferHandle handle{UINT32_MAX};
};

enum BufferIndex {
    view_buffer, candidate_buffer, model_buffer, previous_model_buffer,
    cluster_buffer, position_buffer, vertex_buffer, triangle_buffer, buffer_count
};

void record_dispatch(RDGComputePassBuilder& pass, const RHIComputePipelineRef& pipeline, Extent2D groups) {
    pass.execute([pipeline, groups](RDGPassContext ctx) {
        ctx.command->set_compute_pipeline(pipeline);
        ctx.command->bind_descriptor_set(ctx.descriptors[0]);
        ctx.command->dispatch(groups.width, groups.height, 1);
    }).finish();
}

Extent2D dispatch_shape(uint32_t groups) {
    return {std::min(groups, max_groups_x), (groups + max_groups_x - 1) / max_groups_x};
}

}

struct GpuClusterGeometry {
    std::vector<std::shared_ptr<const MeshClusterGeometry>> sources;
    std::vector<uint32_t> first_cluster;
    std::vector<MeshCluster> clusters;
    std::vector<Vec3> positions;
    std::vector<uint32_t> vertices, triangles;
    std::array<RHIBufferRef, 4> gpu_buffers;
};

struct GpuClusterFrame {
    std::shared_ptr<GpuClusterGeometry> geometry;
    ViewData view;
    std::vector<Candidate> candidates;
    std::vector<Mat4> models;
    std::vector<uint32_t> object_ids;
    std::array<BufferBinding, buffer_count> buffers;
    std::optional<uint64_t> frame_id;
    std::optional<RDGTextureHandle> previous_hi_z, next_hi_z;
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
    if (!compute(clear_, "cluster_raster", "ClearCS") || !compute(reset_hardware_, "cluster_raster", "ResetHardwareDrawCS") ||
        !compute(classify_, "cluster_raster", "ClassifyCS") || !compute(bin_seed_, "cluster_raster", "BinSeedCS") ||
        !compute(bin_remaining_, "cluster_raster", "BinRemainingCS") || !compute(software_, "cluster_raster", "RasterSoftwareCS") ||
        !compute(unpack_depth_, "cluster_raster", "UnpackDepthCS") || !compute(hi_z_, "hi_z", "ReduceHiZCS") ||
        !compute(classify_temporal_, "cluster_raster", "ClassifyTemporalCS") ||
        !compute(reset_sorted_, "cluster_raster", "ResetSortedHardwareCS") ||
        !compute(bin_sorted_main_, "cluster_raster", "BinSortedMainCS") ||
        !compute(bin_sorted_post_, "cluster_raster", "BinSortedPostCS") ||
        !compute(prefix_sorted_, "cluster_raster", "PrefixSortedHardwareCS") ||
        !compute(scatter_sorted_, "cluster_raster", "ScatterSortedHardwareCS") ||
        !compute(reset_software_work_, "cluster_raster", "ResetSoftwareWorkCS") ||
        !compute(compact_software_work_, "cluster_raster", "CompactSoftwareWorkCS") ||
        !compute(build_software_dispatch_, "cluster_raster", "BuildSoftwareDispatchCS") ||
        !compute(software_compact_, "cluster_raster", "RasterCompactSoftwareCS")) return false;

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
    if (!graphics(resolve_, resolve_vertex, "ResolvePS", info)) return false;

    RHIGraphicsPipelineInfo shared_info{};
    shared_info.rasterizer_state.cull_mode = CULL_MODE_NONE;
    shared_info.depth_stencil_state.enable_depth_test = false;
    shared_info.depth_stencil_state.enable_depth_write = false;
    if (compute(clear_shared_, "cluster_raster", "ClearSharedCS") &&
        compute(unpack_shared_depth_, "cluster_raster", "UnpackSharedDepthCS") &&
        graphics(hardware_shared_, hardware_vertex, "HardwareRasterSharedPS", shared_info)) {
        graphics(resolve_shared_, resolve_vertex, "ResolveSharedPS", info);
    }
    compute(software_seed_depth_, "cluster_raster", "RasterSoftwareSeedDepthCS");
    compute(software_compact_seed_depth_, "cluster_raster", "RasterCompactSoftwareSeedDepthCS");
    hardware_info.color_attachment_formats[0] = FORMAT_R32_UINT;
    hardware_info.vertex_input_state.vertex_elements = {
        {.stream_index = 0, .format = FORMAT_R32_UINT, .stride = sizeof(uint32_t), .semantic_name = "PRIMITIVEID"}};
    const auto native_vertex = shader("cluster_raster", "HardwareRasterNativeVS", SHADER_FREQUENCY_VERTEX);
    if (compute(bin_native_seed_, "cluster_raster", "BinNativeSeedCS") &&
        compute(bin_native_remaining_, "cluster_raster", "BinNativeRemainingCS") &&
        compute(compact_native_, "cluster_raster", "CompactNativeHardwareCS") &&
        compute(unpack_native_depth_, "cluster_raster", "UnpackNativeDepthCS") &&
        compute(pack_native_, "cluster_raster", "PackNativeHardwareCS") &&
        graphics(hardware_native_, native_vertex, "HardwareRasterNativePS", hardware_info)) {
        graphics(resolve_native_, resolve_vertex, "ResolveNativePS", info);
    }
    return true;
}

std::shared_ptr<GpuClusterFrame> GpuClusterPass::build(RDGBuilder& graph, std::span<const DrawBatch> batches,
    const Mat4& view_projection, RDGTextureHandle color, RDGTextureHandle depth, Extent2D extent, bool use_hi_z,
    bool async_compute, bool shared_visibility, GpuClusterRasterOptions options, std::optional<uint64_t> frame_id) {
    if (!is_ready() || !extent.width || !extent.height || uint64_t(extent.width) * extent.height * 8 > UINT32_MAX) return nullptr;
    // D3D12 requires a single writer queue for each UAV.
    if (shared_visibility && (async_compute || !supports_shared_visibility())) return nullptr;
    if (options.native_hardware && (shared_visibility || !supports_native_hardware())) return nullptr;
    if (options.software_seed_depth && (!use_hi_z || !supports_software_seed_depth())) return nullptr;
    if (!options.software_edge_limit || options.software_edge_limit > 64) return nullptr;
    const bool temporal = use_hi_z && !options.legacy_seed;
    const bool sorted = options.sort_hardware && !options.native_hardware && !shared_visibility;
    std::unordered_map<const MeshClusterGeometry*, uint32_t> source_indices;
    std::vector<std::shared_ptr<const MeshClusterGeometry>> sources;
    uint32_t candidate_count = 0;
    uint64_t triangle_capacity = 0;
    for (const auto& batch : batches) {
        const auto& source = batch.cluster_geometry;
        if (!source || source->clusters.empty()) continue;
        if (source->clusters.size() > max_candidates - candidate_count) return nullptr;
        candidate_count += uint32_t(source->clusters.size());
        triangle_capacity += source->packed_triangles.size();
        if (source_indices.try_emplace(source.get(), uint32_t(sources.size())).second) sources.push_back(source);
    }
    if (!candidate_count || !triangle_capacity || triangle_capacity > UINT32_MAX / 3 ||
        (options.native_hardware && triangle_capacity > UINT32_MAX / (3 * sizeof(uint32_t)))) return nullptr;

    if (!geometry_ || geometry_->sources != sources) {
        auto geometry = std::make_shared<GpuClusterGeometry>();
        geometry->sources = std::move(sources);
        for (const auto& source : geometry->sources) {
            if (source->positions.size() > UINT32_MAX - geometry->positions.size() ||
                source->vertex_indices.size() > UINT32_MAX - geometry->vertices.size() ||
                source->packed_triangles.size() > UINT32_MAX - geometry->triangles.size()) return nullptr;
            geometry->first_cluster.push_back(uint32_t(geometry->clusters.size()));
            for (auto cluster : source->clusters) {
                cluster.vertex_offset += uint32_t(geometry->vertices.size());
                cluster.triangle_offset += uint32_t(geometry->triangles.size());
                geometry->clusters.push_back(cluster);
            }
            for (uint32_t vertex : source->vertex_indices) geometry->vertices.push_back(uint32_t(geometry->positions.size()) + vertex);
            geometry->positions.insert(geometry->positions.end(), source->positions.begin(), source->positions.end());
            geometry->triangles.insert(geometry->triangles.end(), source->packed_triangles.begin(), source->packed_triangles.end());
        }
        geometry_ = std::move(geometry);
    }

    auto frame = std::make_shared<GpuClusterFrame>();
    frame->geometry = geometry_;
    frame->view = {view_projection, extent, candidate_count, uint32_t(use_hi_z), options.software_edge_limit};
    frame->view.use_legacy_seed = use_hi_z && options.legacy_seed;
    frame->frame_id = frame_id;
    frame->candidates.reserve(candidate_count);
    frame->models.reserve(batches.size());
    if (temporal) frame->object_ids.reserve(batches.size());
    for (const auto& batch : batches) {
        const auto& source = batch.cluster_geometry;
        if (!source || source->clusters.empty()) continue;
        const auto first_cluster = geometry_->first_cluster[source_indices.at(source.get())];
        const auto instance = uint32_t(frame->models.size());
        frame->models.push_back(batch.model_matrix);
        if (temporal) frame->object_ids.push_back(batch.object_id);
        for (uint32_t i = 0; i < source->clusters.size(); ++i) frame->candidates.push_back({instance, first_cluster + i});
    }
    const auto declare = [&](BufferIndex slot, const char* name, RHIBufferInfo info) {
        frame->buffers[slot] = {info, graph.create_buffer(name).import(info, RESOURCE_STATE_COMMON).finish()};
    };
    declare(view_buffer, "ClusterView", {.size = sizeof(ViewData), .memory_usage = MEMORY_USAGE_CPU_TO_GPU, .type = RESOURCE_TYPE_UNIFORM_BUFFER});
    declare(candidate_buffer, "ClusterCandidates", {.size = sizeof(Candidate) * frame->candidates.size(), .stride = sizeof(Candidate), .memory_usage = MEMORY_USAGE_CPU_TO_GPU, .type = RESOURCE_TYPE_BUFFER});
    declare(model_buffer, "ClusterInstances", {.size = sizeof(Mat4) * frame->models.size(), .stride = sizeof(Mat4), .memory_usage = MEMORY_USAGE_CPU_TO_GPU, .type = RESOURCE_TYPE_BUFFER});
    if (temporal) {
        declare(previous_model_buffer, "ClusterPreviousInstances", frame->buffers[model_buffer].info);
        const auto info = get_hi_z_texture_info(extent);
        frame->previous_hi_z = graph.create_texture("ClusterPreviousHiZ").import(info, RESOURCE_STATE_COMMON).finish();
        frame->next_hi_z = graph.create_texture("ClusterHistoryHiZ").import(info, RESOURCE_STATE_COMMON).finish();
        if (!graph.set_texture_final_state(*frame->previous_hi_z, RESOURCE_STATE_COMMON) ||
            !graph.set_texture_final_state(*frame->next_hi_z, RESOURCE_STATE_COMMON)) return nullptr;
    }
    declare(cluster_buffer, "ClusterTable", {.size = sizeof(MeshCluster) * geometry_->clusters.size(), .stride = sizeof(MeshCluster), .memory_usage = MEMORY_USAGE_GPU_ONLY, .type = RESOURCE_TYPE_BUFFER});
    declare(position_buffer, "ClusterPositions", {.size = sizeof(Vec3) * geometry_->positions.size(), .stride = sizeof(Vec3), .memory_usage = MEMORY_USAGE_GPU_ONLY, .type = RESOURCE_TYPE_BUFFER});
    declare(vertex_buffer, "ClusterVertexIndices", {.size = sizeof(uint32_t) * geometry_->vertices.size(), .stride = sizeof(uint32_t), .memory_usage = MEMORY_USAGE_GPU_ONLY, .type = RESOURCE_TYPE_BUFFER});
    declare(triangle_buffer, "ClusterTriangles", {.size = sizeof(uint32_t) * geometry_->triangles.size(), .stride = sizeof(uint32_t), .memory_usage = MEMORY_USAGE_GPU_ONLY, .type = RESOURCE_TYPE_BUFFER});

    const auto buffer = [&](BufferIndex slot) { return frame->buffers[slot].handle; };
    const auto pixel_bytes = uint64_t(extent.width) * extent.height * 8;
    const auto visibility = graph.create_buffer(shared_visibility ? "ClusterSharedVisibility" : "ClusterSoftwareVisibility")
        .size(pixel_bytes).allow_read_write().finish();
    std::optional<RDGBufferHandle> hardware_visibility;
    std::optional<RDGBufferHandle> seed_hardware;
    std::optional<RDGTextureHandle> hardware_depth;
    std::optional<RDGTextureHandle> hardware_primitive;
    std::optional<RDGTextureHandle> seed_depth;
    if (!shared_visibility) {
        hardware_depth = graph.create_texture("ClusterHardwareDepth").extent({extent.width, extent.height, 1})
            .format(FORMAT_D32_SFLOAT).mip_levels(1).allow_depth_stencil().finish();
        if (options.native_hardware) {
            hardware_primitive = graph.create_texture("ClusterHardwarePrimitive").extent({extent.width, extent.height, 1})
                .format(FORMAT_R32_UINT).mip_levels(1).allow_render_target().finish();
            if (use_hi_z) seed_hardware = graph.create_buffer("ClusterSeedHardwareVisibility").size(pixel_bytes).allow_read_write().finish();
        } else {
            hardware_visibility = graph.create_buffer("ClusterHardwareVisibility").size(pixel_bytes).allow_read_write().finish();
        }
    }
    const auto states = graph.create_buffer("ClusterVisibilityStates").size(uint64_t(candidate_count) * sizeof(uint32_t))
        .stride(sizeof(uint32_t)).allow_read_write().finish();
    const Extent2D pixels{(extent.width + 7) / 8, (extent.height + 7) / 8};

    const auto& clear_program = hardware_visibility ? clear_ : clear_shared_;
    auto clear = graph.create_compute_pass("ClusterClearVisibility").root_signature(clear_program.root)
        .read(0, 0, 0, buffer(view_buffer)).read_write(0, 0, 0, visibility);
    if (hardware_visibility) clear.read_write(0, 5, 0, *hardware_visibility);
    record_dispatch(clear, clear_program.pipeline, pixels);
    const auto& classifier = temporal ? classify_temporal_ : classify_;
    auto classify = graph.create_compute_pass("ClusterClassify").root_signature(classifier.root)
        .read(0, 0, 0, buffer(view_buffer))
        .read(0, 0, 0, buffer(cluster_buffer), 0, 0, RESOURCE_TYPE_BUFFER)
        .read(0, 1, 0, buffer(candidate_buffer), 0, 0, RESOURCE_TYPE_BUFFER)
        .read(0, 2, 0, buffer(model_buffer), 0, 0, RESOURCE_TYPE_BUFFER)
        .read_write(0, 1, 0, states);
    if (temporal) {
        classify.read(0, 7, 0, *frame->previous_hi_z)
            .read(0, 16, 0, buffer(previous_model_buffer), 0, 0, RESOURCE_TYPE_BUFFER);
    }
    const auto cluster_groups = dispatch_shape((candidate_count + cluster_threads - 1) / cluster_threads);
    record_dispatch(classify, classifier.pipeline, cluster_groups);

    const auto bind_geometry = [&](auto& pass) {
        pass.read(0, 0, 0, buffer(view_buffer))
            .read(0, 0, 0, buffer(cluster_buffer), 0, 0, RESOURCE_TYPE_BUFFER)
            .read(0, 1, 0, buffer(candidate_buffer), 0, 0, RESOURCE_TYPE_BUFFER)
            .read(0, 2, 0, buffer(model_buffer), 0, 0, RESOURCE_TYPE_BUFFER)
            .read(0, 3, 0, buffer(position_buffer), 0, 0, RESOURCE_TYPE_BUFFER)
            .read(0, 4, 0, buffer(vertex_buffer), 0, 0, RESOURCE_TYPE_BUFFER)
            .read(0, 5, 0, buffer(triangle_buffer), 0, 0, RESOURCE_TYPE_BUFFER);
    };
    const auto rasterize = [&](const char* phase, const Compute& bin, std::optional<RDGTextureHandle> pyramid = std::nullopt) {
        constexpr uint32_t mask_stride = 4 * sizeof(uint32_t);
        const uint32_t draw_count = options.native_hardware ? (candidate_count + cluster_threads - 1) / cluster_threads : 1;
        const auto arguments = graph.create_buffer(std::string("ClusterHardwareDraw") + phase)
            .size(uint64_t(draw_count + uint32_t(options.native_hardware)) * sizeof(RHIIndirectCommand))
            .allow_read_write().allow_indirect().finish();
        auto hardware_list = graph.create_buffer(std::string("ClusterHardwareTriangles") + phase)
            .size(triangle_capacity * sizeof(uint32_t) * (options.native_hardware ? 3 : 1)).stride(sizeof(uint32_t)).allow_read_write();
        if (options.native_hardware) hardware_list.allow_vertex_buffer();
        const auto triangles = hardware_list.finish();
        const auto masks = graph.create_buffer(std::string("ClusterSoftwareTriangles") + phase)
            .size(uint64_t(candidate_count) * mask_stride).stride(mask_stride).allow_read_write().finish();
        std::optional<RDGBufferHandle> counts, sort_keys;
        const auto& reset_program = sorted ? reset_sorted_ : reset_hardware_;
        auto reset = graph.create_compute_pass(std::string("ClusterResetHardwareDraw") + phase).root_signature(reset_program.root);
        if (sorted) {
            counts = graph.create_buffer(std::string("ClusterHardwareBucketCounts") + phase)
                .size(hardware_sort_buckets * sizeof(uint32_t)).stride(sizeof(uint32_t)).allow_read_write().finish();
            sort_keys = graph.create_buffer(std::string("ClusterHardwareSortKeys") + phase)
                .size(uint64_t(candidate_count) * sizeof(uint32_t)).stride(sizeof(uint32_t)).allow_read_write().finish();
            reset.read_write(0, 11, 0, *counts);
        } else {
            reset.read_write(0, 4, 0, arguments);
        }
        record_dispatch(reset, reset_program.pipeline, {1, 1});

        auto binning = graph.create_compute_pass(std::string("ClusterBinTriangles") + phase).root_signature(bin.root)
            .read_write(0, 1, 0, states).read_write(0, 6, 0, masks);
        std::optional<RDGBufferHandle> ordered_masks;
        if (options.native_hardware || sorted) {
            ordered_masks = graph.create_buffer(std::string("ClusterHardwareMasks") + phase)
                .size(uint64_t(candidate_count) * mask_stride).stride(mask_stride).allow_read_write().finish();
            binning.read_write(0, 9, 0, *ordered_masks);
        } else {
            binning.read_write(0, 3, 0, triangles).read_write(0, 4, 0, arguments);
        }
        if (sorted) binning.read_write(0, 11, 0, *counts).read_write(0, 12, 0, *sort_keys);
        bind_geometry(binning);
        if (pyramid) binning.read(0, 7, 0, *pyramid);
        const auto groups = dispatch_shape(candidate_count);
        record_dispatch(binning, bin.pipeline, groups);
        if (sorted) {
            auto prefix = graph.create_compute_pass(std::string("ClusterPrefixHardware") + phase).root_signature(prefix_sorted_.root)
                .read_write(0, 4, 0, arguments).read_write(0, 11, 0, *counts);
            record_dispatch(prefix, prefix_sorted_.pipeline, {1, 1});
            auto scatter = graph.create_compute_pass(std::string("ClusterScatterHardware") + phase).root_signature(scatter_sorted_.root)
                .read(0, 0, 0, buffer(view_buffer)).read(0, 11, 0, *sort_keys, 0, 0, RESOURCE_TYPE_BUFFER)
                .read(0, 13, 0, *ordered_masks, 0, 0, RESOURCE_TYPE_BUFFER)
                .read_write(0, 3, 0, triangles).read_write(0, 11, 0, *counts);
            record_dispatch(scatter, scatter_sorted_.pipeline, cluster_groups);
        } else if (ordered_masks) {
            auto compact = graph.create_compute_pass(std::string("ClusterCompactHardware") + phase).root_signature(compact_native_.root)
                .read(0, 0, 0, buffer(view_buffer))
                .read(0, 13, 0, *ordered_masks, 0, 0, RESOURCE_TYPE_BUFFER)
                .read_write(0, 3, 0, triangles).read_write(0, 4, 0, arguments);
            record_dispatch(compact, compact_native_.pipeline, dispatch_shape(draw_count));
        }

        std::optional<RDGBufferHandle> software_work, software_dispatch;
        if (options.compact_software) {
            software_work = graph.create_buffer(std::string("ClusterSoftwareWork") + phase)
                .size(uint64_t(candidate_count + 1) * sizeof(uint32_t)).stride(sizeof(uint32_t)).allow_read_write().finish();
            software_dispatch = graph.create_buffer(std::string("ClusterSoftwareDispatch") + phase)
                .size(3 * sizeof(uint32_t)).allow_read_write().allow_indirect().finish();
            auto reset_work = graph.create_compute_pass(std::string("ClusterResetSoftwareWork") + phase)
                .root_signature(reset_software_work_.root).read_write(0, 13, 0, *software_work);
            record_dispatch(reset_work, reset_software_work_.pipeline, {1, 1});
            auto compact = graph.create_compute_pass(std::string("ClusterCompactSoftwareWork") + phase)
                .root_signature(compact_software_work_.root).read(0, 0, 0, buffer(view_buffer))
                .read(0, 9, 0, masks, 0, 0, RESOURCE_TYPE_BUFFER).read_write(0, 13, 0, *software_work);
            record_dispatch(compact, compact_software_work_.pipeline, cluster_groups);
            auto dispatch_args = graph.create_compute_pass(std::string("ClusterBuildSoftwareDispatch") + phase)
                .root_signature(build_software_dispatch_.root).read(0, 17, 0, *software_work, 0, 0, RESOURCE_TYPE_BUFFER)
                .read_write(0, 14, 0, *software_dispatch);
            record_dispatch(dispatch_args, build_software_dispatch_.pipeline, {1, 1});
        }

        const bool reject_by_seed = pyramid && options.software_seed_depth;
        const auto& software_program = options.compact_software
            ? (reject_by_seed ? software_compact_seed_depth_ : software_compact_)
            : (reject_by_seed ? software_seed_depth_ : software_);
        auto software = graph.create_compute_pass(std::string("ClusterSoftwareRaster") + phase).root_signature(software_program.root)
            .async_compute(async_compute)
            .read(0, 9, 0, masks, 0, 0, RESOURCE_TYPE_BUFFER).read_write(0, 0, 0, visibility);
        if (reject_by_seed) software.read(0, 12, 0, *seed_depth);
        bind_geometry(software);
        if (software_dispatch) {
            software.indirect_read(*software_dispatch).read(0, 17, 0, *software_work, 0, 0, RESOURCE_TYPE_BUFFER)
                .execute([pipeline = software_program.pipeline, arguments = *software_dispatch](RDGPassContext ctx) {
                    ctx.command->set_compute_pipeline(pipeline);
                    ctx.command->bind_descriptor_set(ctx.descriptors[0]);
                    ctx.command->dispatch_indirect(ctx.builder->resolve(arguments));
                }).finish();
        } else {
            record_dispatch(software, software_program.pipeline, groups);
        }

        const auto& hardware_program = options.native_hardware ? hardware_native_ : shared_visibility ? hardware_shared_ : hardware_;
        auto hardware = graph.create_render_pass(std::string("ClusterHardwareRaster") + phase).root_signature(hardware_program.root)
            .indirect_read(arguments);
        if (options.native_hardware) hardware.vertex_read(triangles);
        else hardware.read(0, 8, 0, triangles, 0, 0, RESOURCE_TYPE_BUFFER);
        const auto load = pyramid ? ATTACHMENT_LOAD_OP_LOAD : ATTACHMENT_LOAD_OP_CLEAR;
        if (hardware_depth) hardware.depth_stencil(*hardware_depth, load, ATTACHMENT_STORE_OP_STORE, 1.0f);
        if (hardware_primitive) hardware.color(0, *hardware_primitive, load, ATTACHMENT_STORE_OP_STORE, {0, 0, 0, 0});
        else if (hardware_visibility) hardware.read_write(0, 5, 0, *hardware_visibility);
        else hardware.read_write(0, 0, 0, visibility);
        bind_geometry(hardware);
        const uint32_t draw_offset = options.native_hardware ? sizeof(RHIIndirectCommand) : 0;
        hardware.execute([pipeline = hardware_program.pipeline, arguments, triangles, extent, draw_offset, draw_count,
            native_hardware = options.native_hardware](RDGPassContext ctx) {
            ctx.command->set_viewport({0, 0}, {extent.width, extent.height});
            ctx.command->set_scissor({0, 0}, {extent.width, extent.height});
            ctx.command->set_graphics_pipeline(pipeline);
            ctx.command->bind_descriptor_set(ctx.descriptors[0]);
            if (native_hardware) ctx.command->bind_vertex_buffer(ctx.builder->resolve(triangles), 0, 0);
            ctx.command->draw_indirect(ctx.builder->resolve(arguments), draw_offset, draw_count);
        }).finish();
    };
    const auto& main = sorted ? bin_sorted_main_ : options.native_hardware ? bin_native_seed_ : bin_seed_;
    rasterize(temporal ? "Main" : "Seed", main);
    const auto bind_native_outputs = [&](auto& pass) {
        pass.read(0, 14, 0, *hardware_primitive)
            .read(0, 15, 0, *hardware_depth, VIEW_TYPE_2D, {TEXTURE_ASPECT_DEPTH, 0, 1, 0, 1});
    };
    if (use_hi_z) {
        seed_depth = graph.create_texture(temporal ? "ClusterMainDepth" : "ClusterSeedDepth").extent({extent.width, extent.height, 1})
            .format(FORMAT_R32_SFLOAT).mip_levels(1).allow_read_write().finish();
        const auto& unpack_program = options.native_hardware ? unpack_native_depth_ : shared_visibility ? unpack_shared_depth_ : unpack_depth_;
        auto unpack = graph.create_compute_pass(temporal ? "ClusterUnpackMainDepth" : "ClusterUnpackSeedDepth").root_signature(unpack_program.root)
            .read(0, 0, 0, buffer(view_buffer)).read(0, 6, 0, visibility, 0, 0, RESOURCE_TYPE_BUFFER)
            .read_write(0, 2, 0, *seed_depth);
        if (hardware_visibility) unpack.read(0, 10, 0, *hardware_visibility, 0, 0, RESOURCE_TYPE_BUFFER);
        if (seed_hardware) {
            bind_native_outputs(unpack);
            unpack.read_write(0, 10, 0, *seed_hardware);
        }
        record_dispatch(unpack, unpack_program.pipeline, pixels);
        const auto pyramid = build_hi_z_pyramid(graph, *seed_depth, extent, TEXTURE_ASPECT_COLOR, hi_z_.root, hi_z_.pipeline,
            temporal ? "ClusterMainHiZ" : "GpuHiZ");
        const auto& post = sorted ? bin_sorted_post_ : options.native_hardware ? bin_native_remaining_ : bin_remaining_;
        rasterize(temporal ? "Post" : "HiZ", post, pyramid);
    }

    const auto& resolve = options.native_hardware ? resolve_native_ : shared_visibility ? resolve_shared_ : resolve_;
    auto resolve_pass = graph.create_render_pass("ClusterResolveColors").root_signature(resolve.root)
        .read(0, 0, 0, buffer(view_buffer)).read(0, 1, 0, buffer(candidate_buffer), 0, 0, RESOURCE_TYPE_BUFFER)
        .read(0, 6, 0, visibility, 0, 0, RESOURCE_TYPE_BUFFER)
        .color(0, color, ATTACHMENT_LOAD_OP_CLEAR, ATTACHMENT_STORE_OP_STORE, {0, 0, 0, 1})
        .depth_stencil(depth, ATTACHMENT_LOAD_OP_CLEAR, ATTACHMENT_STORE_OP_STORE, 1, 0);
    if (hardware_visibility) resolve_pass.read(0, 10, 0, *hardware_visibility, 0, 0, RESOURCE_TYPE_BUFFER);
    if (hardware_primitive) {
        bind_native_outputs(resolve_pass);
        resolve_pass.read(0, 10, 0, seed_hardware.value_or(visibility), 0, 0, RESOURCE_TYPE_BUFFER);
        const auto capture = graph.create_buffer("ClusterHardwareVisibility").size(pixel_bytes).allow_read_write().finish();
        auto pack = graph.create_compute_pass("ClusterPackNativeVisibility").root_signature(pack_native_.root)
            .read(0, 0, 0, buffer(view_buffer)).read(0, 10, 0, seed_hardware.value_or(visibility), 0, 0, RESOURCE_TYPE_BUFFER)
            .read_write(0, 10, 0, capture);
        bind_native_outputs(pack);
        record_dispatch(pack, pack_native_.pipeline, pixels);
    }
    resolve_pass.execute([pipeline = resolve.pipeline, extent](RDGPassContext ctx) {
            ctx.command->set_viewport({0, 0}, {extent.width, extent.height});
            ctx.command->set_scissor({0, 0}, {extent.width, extent.height});
            ctx.command->set_graphics_pipeline(pipeline);
            ctx.command->bind_descriptor_set(ctx.descriptors[0]);
            ctx.command->draw(3, 1, 0, 0);
        }).finish();
    if (temporal) {
        build_hi_z_pyramid(graph, depth, extent, TEXTURE_ASPECT_DEPTH, hi_z_.root, hi_z_.pipeline,
            "ClusterHistoryHiZ", frame->next_hi_z);
    }
    return frame;
}

bool GpuClusterPass::prepare(GpuClusterFrame& frame, RDGBuilder& graph, uint32_t frame_slot) {
    const auto backend = EngineContext::rhi();
    if (!backend) return false;
    auto& geometry = *frame.geometry;
    if (!geometry.gpu_buffers.front()) {
        const std::array<const void*, 4> data{geometry.clusters.data(), geometry.positions.data(), geometry.vertices.data(), geometry.triangles.data()};
        std::array<RHIBufferRef, 4> buffers;
        for (size_t i = 0; i < buffers.size(); ++i) {
            buffers[i] = backend->create_static_buffer(frame.buffers[cluster_buffer + i].info, data[i]);
            if (!buffers[i]) return false;
        }
        geometry.gpu_buffers = std::move(buffers);
    }
    for (size_t i = 0; i < geometry.gpu_buffers.size(); ++i) {
        if (!graph.bind_external_buffer(frame.buffers[cluster_buffer + i].handle, geometry.gpu_buffers[i])) return false;
    }

    std::vector<Mat4> previous_models;
    if (frame.previous_hi_z) {
        if (!history_textures_[0] || history_extent_ != frame.view.extent) {
            const auto info = get_hi_z_texture_info(frame.view.extent);
            std::array textures{backend->create_texture(info), backend->create_texture(info)};
            if (!textures[0] || !textures[1]) return false;
            history_textures_ = std::move(textures);
            history_extent_ = frame.view.extent;
            history_frame_id_.reset();
            history_read_index_ = 0;
        }
        if (!graph.bind_external_texture(*frame.previous_hi_z, history_textures_[history_read_index_]) ||
            !graph.bind_external_texture(*frame.next_hi_z, history_textures_[history_read_index_ ^ 1])) return false;
        frame.view.use_history = frame.frame_id && *frame.frame_id != 0 && history_frame_id_ == *frame.frame_id - 1;
        // Unmatched instances project with a zero matrix and bypass historical occlusion.
        previous_models.resize(frame.models.size(), Mat4::Zero());
        if (frame.view.use_history) {
            frame.view.previous_view_projection = history_view_projection_;
            for (size_t i = 0; i < frame.object_ids.size(); ++i) {
                if (auto previous = history_models_.find(frame.object_ids[i]); previous != history_models_.end())
                    previous_models[i] = previous->second;
            }
        }
    }
    auto& buffers = frame_buffers_[frame_slot % frame_buffers_.size()];
    const std::array<const void*, 4> data{&frame.view, frame.candidates.data(), frame.models.data(), previous_models.data()};
    for (size_t i = 0; i < buffers.size(); ++i) {
        const auto& binding = frame.buffers[i];
        if (i == previous_model_buffer && !frame.previous_hi_z) continue;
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
    if (!frame.next_hi_z || !frame.frame_id) return;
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
