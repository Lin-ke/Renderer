#include "raster_probe.h"
#include "engine/core/utils/profile_session.h"
#include "engine/function/render/render_resource/shader_utils.h"
#include "engine/function/render/render_system/render_system.h"
#include "engine/main/engine_context.h"
#include <algorithm>
#include <cstdio>
#include <random>

namespace sun_temple {
namespace {

constexpr uint32_t group_size = 64;
constexpr uint32_t max_groups_x = 65535;
constexpr uint32_t atomics_per_group = group_size * 8;
constexpr uint32_t hot_pixels = 1024;
enum AtomicPattern { spread, hot, scene_shuffled, scene_ordered, spread_shuffled };
constexpr const char* atomic_pass_names[]{"RasterProbeAtomicSpread", "RasterProbeAtomicHot", "RasterProbeAtomicScene",
    "RasterProbeAtomicSceneOrdered", "RasterProbeAtomicSpreadShuffled"};
using Counts = std::array<uint32_t, 4>;
static_assert(sizeof(Counts) == 16);

Extent2D dispatch_shape(uint32_t groups) {
    return {std::min(groups, max_groups_x), uint32_t((uint64_t(groups) + max_groups_x - 1) / max_groups_x)};
}

void dispatch(RDGComputePassBuilder& pass, const RHIComputePipelineRef& pipeline, Extent2D groups) {
    pass.execute([pipeline, groups](RDGPassContext ctx) {
        ctx.command->set_compute_pipeline(pipeline);
        ctx.command->bind_descriptor_set(ctx.descriptors[0]);
        ctx.command->dispatch(groups.width, groups.height, 1);
    }).finish();
}

void bind_software_inputs(RDGBuilder& graph, RDGComputePassBuilder& pass) {
    pass.read(0, 0, 0, graph.get_buffer("ClusterView"));
    constexpr const char* geometry[]{"ClusterTable", "ClusterCandidates", "ClusterInstances",
        "ClusterPositions", "ClusterVertexIndices", "ClusterTriangles"};
    for (uint32_t binding = 0; binding < std::size(geometry); ++binding)
        pass.read(0, binding, 0, graph.get_buffer(geometry[binding]), 0, 0, RESOURCE_TYPE_BUFFER);
    pass.read(0, 9, 0, graph.get_buffer("ClusterSoftwareTrianglesHiZ"), 0, 0, RESOURCE_TYPE_BUFFER);
}

}

bool RasterProbe::init() {
    const auto backend = EngineContext::rhi();
    if (!backend || !backend->supports_int64_buffer_atomics()) return false;
    const auto compile = [&](Kernel& kernel, const char* file, const char* entry) {
        const auto shader = backend->create_shader({.entry = entry, .frequency = SHADER_FREQUENCY_COMPUTE,
            .code = render::ShaderUtils::load_builtin_shader(file, entry)});
        if (!shader) return false;
        RHIRootSignatureInfo layout;
        kernel.root = backend->create_root_signature(layout.add_entry_from_reflect(shader));
        if (!kernel.root) return false;
        kernel.pipeline = backend->create_compute_pipeline({.compute_shader = shader, .root_signature = kernel.root});
        return bool(kernel.pipeline);
    };
    return compile(full_, "cluster_raster", "RasterSoftwareCS") &&
        compile(count_, "cluster_raster_probe", "RasterProbeCountCS") &&
        compile(seed_depth_count_, "cluster_raster_probe", "RasterProbeSeedDepthCountCS") &&
        compile(checksum_, "cluster_raster_probe", "RasterProbeChecksumCS") &&
        compile(clear_histogram_, "cluster_raster_probe", "RasterProbeClearHistogramCS") &&
        compile(clear_visibility_, "cluster_raster_probe", "RasterProbeClearVisibilityCS") &&
        compile(atomics_, "cluster_raster_probe", "RasterProbeAtomicCS");
}

bool RasterProbe::record(RDGBuilder& graph, const RenderPacket& packet) {
    auto candidate_handle = graph.get_buffer("ClusterCandidates");
    auto color_handle = graph.get_texture("BackBuffer");
    auto resolved = graph.get_render_pass("ClusterResolveColors");
    auto* candidate_node = dynamic_cast<RDGBufferNode*>(graph.get_graph()->GetNode(candidate_handle.id()));
    auto* color_node = dynamic_cast<RDGTextureNode*>(graph.get_graph()->GetNode(color_handle.id()));
    if (!candidate_node || !color_node || resolved.id() == UINT32_MAX) return false;
    const auto& extent = color_node->get_info().extent;
    const auto pixels = uint64_t(extent.width) * extent.height;
    const auto candidates = candidate_node->get_info().size / (2 * sizeof(uint32_t));
    if (!pixels || pixels * 8 > UINT32_MAX || !candidates || candidates > UINT32_MAX) return false;

    if (packet.frame_id == 0) {
        candidate_count_ = uint32_t(candidates);
        pixel_count_ = uint32_t(pixels);
        const uint64_t count_bytes = candidates * sizeof(Counts);
        const uint64_t histogram_bytes = pixels * sizeof(uint32_t);
        const auto groups = graph.create_buffer("RasterProbeCounts").size(count_bytes).stride(sizeof(Counts)).allow_read_write().finish();
        const auto histogram = graph.create_buffer("RasterProbeHistogram").size(histogram_bytes)
            .stride(sizeof(uint32_t)).allow_read_write().finish();
        const auto rejected = graph.create_buffer("RasterProbeSeedDepthCounts").size(count_bytes).stride(sizeof(Counts)).allow_read_write().finish();
        const auto readback = graph.create_buffer("RasterProbeReadback").size(2 * count_bytes + histogram_bytes)
            .memory_usage(MEMORY_USAGE_GPU_TO_CPU).finish();
        auto clear = graph.create_compute_pass("RasterProbeClearHistogram").depends_on(resolved)
            .root_signature(clear_histogram_.root).read_write(0, 7, 0, histogram);
        dispatch(clear, clear_histogram_.pipeline, dispatch_shape((pixel_count_ + group_size - 1) / group_size));
        auto count = graph.create_compute_pass("RasterProbeCount").root_signature(count_.root)
            .read_write(0, 7, 0, histogram).read_write(0, 8, 0, groups);
        bind_software_inputs(graph, count);
        dispatch(count, count_.pipeline, dispatch_shape(candidate_count_));
        auto depth_count = graph.create_compute_pass("RasterProbeCountSeedDepth").depends_on(resolved)
            .root_signature(seed_depth_count_.root).read(0, 12, 0, graph.get_texture("ClusterSeedDepth"))
            .read_write(0, 8, 0, rejected);
        bind_software_inputs(graph, depth_count);
        dispatch(depth_count, seed_depth_count_.pipeline, dispatch_shape(candidate_count_));
        graph.create_copy_pass("RasterProbeCopyCounts").read_buffer(groups).read_buffer(histogram).read_buffer(rejected).write_buffer(readback)
            .execute([groups, histogram, rejected, readback, count_bytes, histogram_bytes](RDGPassContext ctx) {
                const auto dst = ctx.builder->resolve(readback);
                ctx.command->copy_buffer(ctx.builder->resolve(groups), 0, dst, 0, count_bytes);
                ctx.command->copy_buffer(ctx.builder->resolve(histogram), 0, dst, count_bytes, histogram_bytes);
                ctx.command->copy_buffer(ctx.builder->resolve(rejected), 0, dst, count_bytes + histogram_bytes, count_bytes);
            }).finish();
        return graph.extract_buffer(readback, readback_);
    }
    if (!atomic_count_ || candidates != candidate_count_ || pixels != pixel_count_) return false;

    const auto variant = (packet.frame_id - 1) % (atomic_inputs_.size() + 2);
    if (variant == 1) {
        const auto checksums = graph.create_buffer("RasterProbeChecksums").size(candidates * sizeof(Counts))
            .stride(sizeof(Counts)).allow_read_write().finish();
        auto pass = graph.create_compute_pass("RasterProbeChecksum").depends_on(resolved).never_cull()
            .root_signature(checksum_.root).read_write(0, 8, 0, checksums);
        bind_software_inputs(graph, pass);
        dispatch(pass, checksum_.pipeline, dispatch_shape(candidate_count_));
        return true;
    }

    const auto visibility = graph.create_buffer("RasterProbeVisibility").size(pixels * 8).allow_read_write().finish();
    auto clear = graph.create_compute_pass("RasterProbeClearVisibility").depends_on(resolved)
        .root_signature(clear_visibility_.root).read_write(0, 0, 0, visibility);
    dispatch(clear, clear_visibility_.pipeline, dispatch_shape((pixel_count_ + group_size - 1) / group_size));
    if (variant == 0) {
        auto pass = graph.create_compute_pass("RasterProbeFull").never_cull()
            .root_signature(full_.root).read_write(0, 0, 0, visibility);
        bind_software_inputs(graph, pass);
        dispatch(pass, full_.pipeline, dispatch_shape(candidate_count_));
    } else {
        const auto pattern = size_t(variant - 2);
        const auto input = graph.create_buffer("RasterProbeAddresses").import(atomic_inputs_[pattern], RESOURCE_STATE_COMMON).finish();
        auto pass = graph.create_compute_pass(atomic_pass_names[pattern]).never_cull().root_signature(atomics_.root)
            .read(0, 11, 0, input, 0, 0, RESOURCE_TYPE_BUFFER).read_write(0, 0, 0, visibility);
        dispatch(pass, atomics_.pipeline, dispatch_shape((atomic_count_ + atomics_per_group - 1) / atomics_per_group));
    }
    return true;
}

bool RasterProbe::prepare_atomic_inputs() {
    const auto backend = EngineContext::rhi();
    if (!readback_ || !backend) return false;
    const auto* data = static_cast<const uint32_t*>(readback_->map());
    if (!data) return false;
    uint64_t selected = 0, rasterized = 0, tested = 0, covered = 0, active_groups = 0;
    const auto* histogram = data + size_t(candidate_count_) * 4;
    const auto* rejected = histogram + pixel_count_;
    uint64_t rejected_hits = 0;
    std::vector<uint32_t> group_samples;
    group_samples.reserve(candidate_count_);
    for (uint32_t i = 0; i < candidate_count_; ++i) {
        const auto* counts = data + size_t(i) * 4;
        selected += counts[0];
        rasterized += counts[1];
        tested += counts[2];
        covered += counts[3];
        active_groups += counts[0] != 0;
        rejected_hits += rejected[size_t(i) * 4 + 3];
        if (counts[0]) group_samples.push_back(counts[2]);
    }
    uint64_t histogram_hits = 0;
    uint32_t unique = 0, max_overlap = 0;
    for (uint32_t pixel = 0; pixel < pixel_count_; ++pixel) {
        const auto count = histogram[pixel];
        histogram_hits += count;
        unique += count != 0;
        max_overlap = std::max(max_overlap, count);
    }
    if (histogram_hits != covered || rejected_hits > covered || !covered || covered > UINT32_MAX / sizeof(uint32_t) ||
        tested < covered || selected < rasterized) {
        readback_->unmap();
        return false;
    }
    atomic_count_ = uint32_t(covered);
    std::vector<uint32_t> addresses;
    addresses.reserve(atomic_count_);
    for (uint32_t pixel = 0; pixel < pixel_count_; ++pixel)
        addresses.insert(addresses.end(), histogram[pixel], pixel);
    readback_->unmap();
    readback_.reset();

    std::mt19937 random(42);
    const RHIBufferInfo info{.size = uint64_t(atomic_count_) * sizeof(uint32_t),
        .stride = sizeof(uint32_t), .memory_usage = MEMORY_USAGE_GPU_ONLY, .type = RESOURCE_TYPE_BUFFER};
    atomic_inputs_[scene_ordered] = backend->create_static_buffer(info, addresses.data());
    std::shuffle(addresses.begin(), addresses.end(), random);
    atomic_inputs_[scene_shuffled] = backend->create_static_buffer(info, addresses.data());
    for (uint32_t i = 0; i < atomic_count_; ++i) addresses[i] = i % pixel_count_;
    atomic_inputs_[spread] = backend->create_static_buffer(info, addresses.data());
    std::shuffle(addresses.begin(), addresses.end(), random);
    atomic_inputs_[spread_shuffled] = backend->create_static_buffer(info, addresses.data());
    const auto hot_set = std::min(pixel_count_, hot_pixels);
    for (uint32_t i = 0; i < atomic_count_; ++i) addresses[i] = i % hot_set;
    atomic_inputs_[hot] = backend->create_static_buffer(info, addresses.data());
    if (std::ranges::any_of(atomic_inputs_, [](const auto& input) { return !input; })) return false;
    backend->get_immediate_command()->submit_pending();

    auto& profile = ProfileSession::instance();
    std::ranges::sort(group_samples);
    const auto p50_samples = group_samples[(group_samples.size() - 1) / 2];
    const auto p95_samples = group_samples[(group_samples.size() * 95 - 1) / 100];
    const auto max_samples = group_samples.back();
    profile.set_metadata("raster_probe_candidates", std::to_string(candidate_count_));
    profile.set_metadata("raster_probe_active_groups", std::to_string(active_groups));
    profile.set_metadata("raster_probe_selected_triangles", std::to_string(selected));
    profile.set_metadata("raster_probe_rasterized_triangles", std::to_string(rasterized));
    profile.set_metadata("raster_probe_tested_samples", std::to_string(tested));
    profile.set_metadata("raster_probe_fragment_hits", std::to_string(covered));
    profile.set_metadata("raster_probe_seed_depth_rejected_hits", std::to_string(rejected_hits));
    profile.set_metadata("raster_probe_group_samples_p50", std::to_string(p50_samples));
    profile.set_metadata("raster_probe_group_samples_p95", std::to_string(p95_samples));
    profile.set_metadata("raster_probe_group_samples_max", std::to_string(max_samples));
    profile.set_metadata("raster_probe_unique_pixels", std::to_string(unique));
    profile.set_metadata("raster_probe_max_pixel_overlap", std::to_string(max_overlap));
    profile.set_metadata("raster_probe_atomic_hot_pixels", std::to_string(hot_set));
    std::printf("Raster probe: %u candidates, %llu active groups, %llu selected triangles, %llu with a valid raster footprint\n",
        candidate_count_, static_cast<unsigned long long>(active_groups), static_cast<unsigned long long>(selected),
        static_cast<unsigned long long>(rasterized));
    std::printf("Raster probe: %llu tested samples, %u fragment hits, %u unique pixels, max %u hits/pixel\n",
        static_cast<unsigned long long>(tested), atomic_count_, unique, max_overlap);
    std::printf("Raster probe: seed depth rejects %llu hits; samples per active group p50 %u, p95 %u, max %u\n",
        static_cast<unsigned long long>(rejected_hits), p50_samples, p95_samples, max_samples);
    return true;
}

}
