#include "test/test_assertions.h"
#include "test/test_utils.h"
#include "engine/core/utils/path_utils.h"
#include "engine/function/render/render_pass/gpu_cluster_pass.h"
#include "engine/function/render/render_resource/mesh.h"
#include "engine/function/render/render_system/render_system.h"
#include "engine/main/engine_context.h"
#include <algorithm>
#include <cereal/archives/binary.hpp>
#include <sstream>

namespace {

MeshRef plane(float half_extent, float depth, uint32_t cells) {
    std::vector<Vec3> positions;
    std::vector<uint32_t> indices;
    for (uint32_t y = 0; y <= cells; ++y) {
        for (uint32_t x = 0; x <= cells; ++x) {
            positions.emplace_back((2.0f * float(x) / float(cells) - 1.0f) * half_extent,
                (2.0f * float(y) / float(cells) - 1.0f) * half_extent, depth);
            if (x == cells || y == cells) continue;
            const auto vertex = y * (cells + 1) + x;
            const auto next = vertex + cells + 1;
            indices.insert(indices.end(), {vertex, vertex + 1, next + 1, vertex, next + 1, next});
        }
    }
    return Mesh::Create(positions, {}, {}, {}, indices);
}

using Pixel = std::array<uint8_t, 4>;

Pixel cluster_color(uint32_t id) {
    const auto hash = (id + 1) * 0x9e3779b9u;
    return {uint8_t(hash), uint8_t(hash >> 8), uint8_t(hash >> 16), 255};
}

}

TEST_CASE("Hardware and software clusters share visibility and stay stable under Hi-Z during camera motion", "[render][gpu_clusters][dx12]") {
    test_utils::TestContext::reset();
    auto backend = EngineContext::rhi();
    if (!backend->supports_int64_buffer_atomics()) SKIP("Shader Model 6.6 buffer int64 atomics required");
    backend->check_debug_messages();

    const auto front = plane(0.6f, 2.0f, 1);
    const auto rear = plane(0.25f, 5.0f, 10);
    const auto detail = plane(0.05f, 1.5f, 1);
    const auto coplanar = plane(0.6f, 2.0f, 1);
    const auto front_geometry = front->prepare_cluster_geometry();
    const auto rear_geometry = rear->prepare_cluster_geometry();
    const auto detail_geometry = detail->prepare_cluster_geometry();
    const auto coplanar_geometry = coplanar->prepare_cluster_geometry();
    REQUIRE((front_geometry && rear_geometry && detail_geometry && coplanar_geometry));
    REQUIRE(front_geometry->clusters.size() == 1);
    REQUIRE(rear_geometry->clusters.size() > 1);
    CHECK(rear_geometry->packed_triangles.size() == rear->get_index_count() / 3);

    std::stringstream cooked(std::ios::in | std::ios::out | std::ios::binary);
    { cereal::BinaryOutputArchive archive(cooked); archive(*rear); }
    Mesh reloaded;
    { cereal::BinaryInputArchive archive(cooked); archive(reloaded); }
    const auto cooked_geometry = reloaded.prepare_cluster_geometry();
    REQUIRE(cooked_geometry);
    CHECK(cooked_geometry->packed_triangles == rear_geometry->packed_triangles);
    CHECK(cooked_geometry->vertex_indices == rear_geometry->vertex_indices);

    auto detail_model = Mat4::Identity();
    detail_model.m[3][0] = 0.3f;
    detail_model.m[3][1] = 0.24f;
    std::vector<render::DrawBatch> batches{{.cluster_geometry = front_geometry}, {.cluster_geometry = cooked_geometry},
        {.model_matrix = detail_model, .cluster_geometry = detail_geometry}};
    auto outside_model = Mat4::Identity();
    outside_model.m[3][0] = 30.0f;
    constexpr uint32_t outside_count = 64;
    // Put the two visible coplanar quads in different native indirect draw blocks.
    batches.insert(batches.end(), outside_count, {.model_matrix = outside_model, .cluster_geometry = front_geometry});
    batches.push_back({.cluster_geometry = coplanar_geometry});
    for (uint32_t i = 0; i < batches.size(); ++i) batches[i].object_id = i + 1;
    render::GpuClusterPass pass;
    REQUIRE(pass.init(FORMAT_R8G8B8A8_UNORM, FORMAT_D32_SFLOAT));
    REQUIRE(pass.supports_shared_visibility());
    REQUIRE(pass.supports_native_hardware());
    REQUIRE(pass.supports_software_seed_depth());
    const auto graphics_queue = backend->get_queue({QUEUE_TYPE_GRAPHICS, 0});
    auto pool = backend->create_command_pool({graphics_queue});
    REQUIRE(pool);
    const auto compute_queue = backend->get_queue({QUEUE_TYPE_COMPUTE, 0});
    const auto compute_pool = compute_queue ? backend->create_command_pool({compute_queue}) : nullptr;
    if (compute_queue) {
        REQUIRE(compute_pool);
        CHECK(compute_queue->raw_handle() != graphics_queue->raw_handle());
    }
    constexpr Extent2D extent{129, 127};
    auto projection = Mat4::Identity();
    projection.m[2][2] = 100.0f / 99.9f;
    projection.m[2][3] = 1.0f;
    projection.m[3][2] = -10.0f / 99.9f;
    projection.m[3][3] = 0.0f;
    std::array<std::array<std::vector<uint8_t>, 2>, 2> images;
    std::array<std::array<std::vector<uint64_t>, 2>, 2> visibility;
    std::array<uint32_t, 2> culled{};
    const auto detail_id = uint32_t(front_geometry->clusters.size() + cooked_geometry->clusters.size());
    const auto count = detail_id + uint32_t(detail_geometry->clusters.size() + coplanar_geometry->clusters.size() +
        outside_count * front_geometry->clusters.size());
    constexpr uint32_t pixel_count = extent.width * extent.height;
    constexpr uint32_t visibility_bytes = pixel_count * sizeof(uint64_t);
    struct Variant {
        uint32_t hi_z;
        bool shared_visibility;
        bool async_compute;
        render::GpuClusterRasterOptions options;
    };
    const Variant variants[] = {
        {0, false, false, {}}, {1, false, false, {}},
        {0, true, false, {}}, {1, true, false, {}},
        {0, false, false, {.native_hardware = true}}, {1, false, false, {.native_hardware = true}},
        {1, false, false, {.software_seed_depth = true}},
        {1, false, false, {.native_hardware = true, .software_seed_depth = true}},
        {0, false, true, {}}, {1, false, true, {}}
    };
    for (uint32_t camera = 0; camera < 2; ++camera) {
        auto view = Mat4::Identity();
        view.m[3][0] = -1.2f * float(camera);
        for (auto [hi_z, shared_visibility, async_compute, options] : variants) {
            if (async_compute && !compute_pool) continue;
            const bool reference = !shared_visibility && !async_compute && !options.native_hardware && !options.software_seed_depth;
            CAPTURE(camera, hi_z, async_compute, shared_visibility, options.native_hardware, options.software_seed_depth);
            RDGBuilder graph;
            const auto color = graph.create_texture("ClusterTestColor").extent({extent.width, extent.height, 1})
                .format(FORMAT_R8G8B8A8_UNORM).allow_render_target().finish();
            const auto depth = graph.create_texture("ClusterTestDepth").extent({extent.width, extent.height, 1})
                .format(FORMAT_D32_SFLOAT).allow_depth_stencil().finish();
            options.legacy_seed = hi_z != 0;
            options.sort_hardware = false;
            auto frame = pass.build(graph, batches, view * projection, color, depth, extent, hi_z != 0,
                async_compute, shared_visibility, options);
            REQUIRE(frame);
            RHITextureRef output;
            REQUIRE(graph.extract_texture(color, output));
            const uint32_t byte_count = count * sizeof(uint32_t);
            auto readback = backend->create_buffer({.size = byte_count, .memory_usage = MEMORY_USAGE_GPU_TO_CPU});
            REQUIRE(readback);
            const auto dst = graph.create_buffer("ClusterStatesReadback").import(readback, RESOURCE_STATE_TRANSFER_DST).finish();
            const auto src = graph.get_buffer("ClusterVisibilityStates");
            const auto draw_args = graph.get_buffer("ClusterHardwareDrawSeed");
            auto draw_readback = backend->create_buffer({.size = sizeof(RHIIndirectCommand), .memory_usage = MEMORY_USAGE_GPU_TO_CPU});
            REQUIRE(draw_readback);
            const auto draw_dst = graph.create_buffer("ClusterDrawReadback").import(draw_readback, RESOURCE_STATE_TRANSFER_DST).finish();
            const auto first = graph.get_buffer(shared_visibility ? "ClusterSharedVisibility" : "ClusterSoftwareVisibility");
            const auto hardware = shared_visibility ? RDGBufferHandle{UINT32_MAX} : graph.get_buffer("ClusterHardwareVisibility");
            auto visibility_readback = backend->create_buffer({
                .size = shared_visibility ? visibility_bytes : 2 * visibility_bytes,
                .memory_usage = MEMORY_USAGE_GPU_TO_CPU});
            REQUIRE(visibility_readback);
            const auto visibility_dst = graph.create_buffer("ClusterVisibilityReadback").import(visibility_readback, RESOURCE_STATE_TRANSFER_DST).finish();
            auto copy_visibility = graph.create_copy_pass("ReadClusterVisibility").read_buffer(first).write_buffer(visibility_dst);
            if (!shared_visibility) copy_visibility.read_buffer(hardware);
            copy_visibility.execute([first, hardware, visibility_dst, shared_visibility](RDGPassContext ctx) {
                    const auto dst = ctx.builder->resolve(visibility_dst);
                    ctx.command->copy_buffer(ctx.builder->resolve(first), 0, dst, 0, visibility_bytes);
                    if (!shared_visibility) ctx.command->copy_buffer(ctx.builder->resolve(hardware), 0, dst, visibility_bytes, visibility_bytes);
                }).finish();
            graph.create_copy_pass("ReadClusterStates").read_buffer(src).read_buffer(draw_args).write_buffer(dst).write_buffer(draw_dst)
                .execute([src, dst, byte_count, draw_args, draw_dst](RDGPassContext ctx) {
                    ctx.command->copy_buffer(ctx.builder->resolve(src), 0, ctx.builder->resolve(dst), 0, byte_count);
                    ctx.command->copy_buffer(ctx.builder->resolve(draw_args), 0, ctx.builder->resolve(draw_dst), 0, sizeof(RHIIndirectCommand));
                }).finish();
            REQUIRE(graph.compile());
            REQUIRE(pass.prepare(*frame, graph, hi_z));
            backend->get_immediate_command()->submit_pending();
            auto fence = backend->create_fence(true);
            REQUIRE(fence);
            if (async_compute) {
                std::vector<RDGQueueCommands> steps;
                REQUIRE(graph.record_async_pipeline(hi_z, steps));
                REQUIRE(steps.size() == 2 + hi_z);
                for (size_t i = 0; i + 1 < steps.size(); ++i)
                    CHECK((steps[i].compute && steps[i].parallel_graphics));
                const auto record = [&](const RHICommandListRef& list, const RHICommandPoolRef& native_pool) -> RHICommandContextRef {
                    if (!list) return {};
                    auto context = backend->create_command_context(native_pool);
                    REQUIRE(context);
                    context->set_explicit_barriers(true);
                    context->begin_command();
                    list->replay(context);
                    context->end_command();
                    return context;
                };
                std::vector<RHIAsyncComputeSubmission> submissions;
                for (const auto& step : steps) submissions.push_back({
                    record(step.graphics, pool), record(step.compute, compute_pool), record(step.parallel_graphics, pool)});
                REQUIRE(graphics_queue->submit_async(submissions, fence));
            } else {
                auto command = pool->create_command_list(true);
                REQUIRE(command);
                command->begin_command();
                REQUIRE(graph.execute_compiled(command, hi_z));
                command->end_command();
                command->execute(fence);
            }
            fence->wait();
            REQUIRE(output);
            std::vector<uint8_t> pixels(extent.width * extent.height * 4);
            REQUIRE(backend->create_command_context(nullptr)->read_texture(output, pixels.data(), pixels.size()));
            if (reference) images[camera][hi_z] = std::move(pixels);
            else CHECK(pixels == images[camera][hi_z]);
            const auto* packed = static_cast<const uint64_t*>(visibility_readback->map());
            REQUIRE(packed);
            auto& split = visibility[camera][hi_z];
            if (shared_visibility || options.software_seed_depth) {
                bool same_visibility = true;
                for (size_t i = 0; i < pixel_count; ++i) {
                    const auto result = shared_visibility ? packed[i] : (std::min)(packed[i], packed[i + pixel_count]);
                    same_visibility &= result == (std::min)(split[i], split[i + pixel_count]);
                }
                CHECK(same_visibility);
            } else if (reference) {
                split.assign(packed, packed + 2 * pixel_count);
            } else {
                CHECK(std::equal(packed, packed + 2 * pixel_count, split.begin()));
            }
            visibility_readback->unmap();
            const auto* states = static_cast<const uint32_t*>(readback->map());
            REQUIRE(states);
            if (hi_z) {
                const auto culled_count = uint32_t(std::count(states, states + count, 3u));
                if (reference) culled[camera] = culled_count;
                else CHECK(culled_count == culled[camera]);
            }
            readback->unmap();
            const auto* draw = static_cast<const RHIIndirectCommand*>(draw_readback->map());
            REQUIRE(draw);
            // Both coplanar large quads go to hardware, with the lower primitive ID winning depth ties.
            CHECK(draw->vertex_count == 12);
            CHECK(draw->instance_count == 1);
            draw_readback->unmap();
        }
        CHECK(images[camera][0] == images[camera][1]);
    }
    for (const uint64_t frame_id : {0, 1, 2, 4}) {
        CAPTURE(frame_id);
        const bool moved = frame_id >= 2;
        auto view = Mat4::Identity();
        if (moved) view.m[3][0] = -1.2f;
        RDGBuilder graph;
        const auto color = graph.create_texture("TemporalColor").extent({extent.width, extent.height, 1})
            .format(FORMAT_R8G8B8A8_UNORM).allow_render_target().finish();
        const auto depth = graph.create_texture("TemporalDepth").extent({extent.width, extent.height, 1})
            .format(FORMAT_D32_SFLOAT).allow_depth_stencil().finish();
        const auto frame = pass.build(graph, batches, view * projection, color, depth, extent, true, false, false, {}, frame_id);
        REQUIRE(frame);
        RHITextureRef output;
        REQUIRE(graph.extract_texture(color, output));
        const uint32_t bytes = count * sizeof(uint32_t);
        const auto states = graph.get_buffer("ClusterVisibilityStates");
        const auto main_dispatch = graph.get_buffer("ClusterSoftwareDispatchMain");
        const auto post_dispatch = graph.get_buffer("ClusterSoftwareDispatchPost");
        constexpr uint32_t dispatch_bytes = 3 * sizeof(uint32_t);
        auto readback = backend->create_buffer({.size = bytes + 2 * dispatch_bytes, .memory_usage = MEMORY_USAGE_GPU_TO_CPU});
        REQUIRE(readback);
        const auto dst = graph.create_buffer("TemporalStatesReadback").import(readback, RESOURCE_STATE_TRANSFER_DST).finish();
        graph.create_copy_pass("ReadTemporalStates").read_buffer(states).read_buffer(main_dispatch).read_buffer(post_dispatch).write_buffer(dst)
            .execute([states, main_dispatch, post_dispatch, dst, bytes](RDGPassContext ctx) {
                const auto buffer = ctx.builder->resolve(dst);
                ctx.command->copy_buffer(ctx.builder->resolve(states), 0, buffer, 0, bytes);
                ctx.command->copy_buffer(ctx.builder->resolve(main_dispatch), 0, buffer, bytes, dispatch_bytes);
                ctx.command->copy_buffer(ctx.builder->resolve(post_dispatch), 0, buffer, bytes + dispatch_bytes, dispatch_bytes);
            }).finish();
        REQUIRE(graph.compile());
        REQUIRE(pass.prepare(*frame, graph, 0));
        backend->get_immediate_command()->submit_pending();
        const auto command = pool->create_command_list(true);
        const auto fence = backend->create_fence(true);
        REQUIRE((command && fence));
        command->begin_command();
        REQUIRE(graph.execute_compiled(command, 0));
        command->end_command();
        command->execute(fence);
        pass.publish_history(*frame);
        fence->wait();
        REQUIRE(output);
        std::vector<uint8_t> pixels(extent.width * extent.height * 4);
        REQUIRE(backend->create_command_context(nullptr)->read_texture(output, pixels.data(), pixels.size()));
        CHECK(pixels == images[moved][0]);
        const auto* values = static_cast<const uint32_t*>(readback->map());
        REQUIRE(values);
        const auto deferred = std::count(values, values + count, 2u);
        const auto rejected = std::count(values, values + count, 3u);
        const std::array main_groups{values[count], values[count + 1], values[count + 2]};
        const std::array post_groups{values[count + 3], values[count + 4], values[count + 5]};
        readback->unmap();
        CHECK((main_groups[0] > 0 && main_groups[0] < count && main_groups[1] == 1 && main_groups[2] == 1));
        CHECK((post_groups[0] < count && post_groups[1] == 1 && post_groups[2] == 1));
        CHECK((post_groups[0] > 0) == (frame_id == 2));
        CHECK(rejected == (frame_id == 1 ? culled[0] : 0));
        if (frame_id == 2) CHECK(deferred > 0);
        else CHECK(deferred == 0);
    }
    const auto pixel = [&](uint32_t camera, uint32_t x, uint32_t y) {
        Pixel rgba;
        std::copy_n(images[camera][1].data() + (y * extent.width + x) * 4, 4, rgba.data());
        return rgba;
    };
    CHECK(pixel(0, 64, 63) == cluster_color(0));
    CHECK(pixel(0, 77, 53) == cluster_color(detail_id));
    CHECK(pixel(1, 26, 63) == cluster_color(0));
    const auto revealed = pixel(1, 49, 63);
    bool rear_cluster_visible = false;
    for (uint32_t id = 1; id < detail_id; ++id) rear_cluster_visible |= revealed == cluster_color(id);
    CHECK(rear_cluster_visible);
    CHECK(culled[0] == cooked_geometry->clusters.size());
    CHECK(culled[1] == 0);
    CHECK_FALSE(backend->check_debug_messages("GPU cluster hybrid raster and moving camera"));

    const auto result_dir = utils::get_engine_path() / "build/test-results/gpu-cluster";
    std::filesystem::create_directories(result_dir);
    CHECK(test_utils::save_screenshot_png((result_dir / "camera-before.png").string(), extent.width, extent.height, images[0][1]));
    CHECK(test_utils::save_screenshot_png((result_dir / "camera-after.png").string(), extent.width, extent.height, images[1][1]));
    test_utils::TestContext::reset();
}

TEST_CASE("Cluster hardware indirect draws prioritize near depth then screen coverage", "[render][gpu_clusters][dx12]") {
    test_utils::TestContext::reset();
    auto backend = EngineContext::rhi();
    if (!backend->supports_int64_buffer_atomics()) SKIP("Shader Model 6.6 buffer int64 atomics required");
    backend->check_debug_messages();
    auto far_left = Mat4::Identity();
    far_left.m[3][0] = -3.25f;
    auto near_right = Mat4::Identity();
    near_right.m[3][0] = 1.32f;
    const std::array batches{
        render::DrawBatch{.model_matrix = far_left, .cluster_geometry = plane(1.55f, 5.0f, 1)->prepare_cluster_geometry()},
        render::DrawBatch{.cluster_geometry = plane(0.8f, 2.0f, 1)->prepare_cluster_geometry()},
        render::DrawBatch{.model_matrix = near_right, .cluster_geometry = plane(0.31f, 2.0f, 1)->prepare_cluster_geometry()},
    };
    REQUIRE(std::ranges::all_of(batches, [](const auto& batch) {
        return batch.cluster_geometry && batch.cluster_geometry->clusters.size() == 1;
    }));
    render::GpuClusterPass pass;
    REQUIRE(pass.init(FORMAT_R8G8B8A8_UNORM, FORMAT_D32_SFLOAT));
    constexpr Extent2D extent{129, 127};
    auto projection = Mat4::Identity();
    projection.m[2][2] = 100.0f / 99.9f;
    projection.m[2][3] = 1.0f;
    projection.m[3][2] = -10.0f / 99.9f;
    projection.m[3][3] = 0.0f;
    RDGBuilder graph;
    const auto color = graph.create_texture("OrderColor").extent({extent.width, extent.height, 1})
        .format(FORMAT_R8G8B8A8_UNORM).allow_render_target().finish();
    const auto depth = graph.create_texture("OrderDepth").extent({extent.width, extent.height, 1})
        .format(FORMAT_D32_SFLOAT).allow_depth_stencil().finish();
    const auto frame = pass.build(graph, batches, projection, color, depth, extent, true, false, false,
        {.software_edge_limit = 12}, 0);
    REQUIRE(frame);
    RHITextureRef output;
    REQUIRE(graph.extract_texture(color, output));
    const auto triangles = graph.get_buffer("ClusterHardwareTrianglesMain");
    const auto arguments = graph.get_buffer("ClusterHardwareDrawMain");
    constexpr std::array<uint32_t, 6> expected{128, 129, 256, 257, 0, 1};
    auto readback = backend->create_buffer({
        .size = sizeof(expected) + sizeof(RHIIndirectCommand), .memory_usage = MEMORY_USAGE_GPU_TO_CPU});
    REQUIRE(readback);
    const auto dst = graph.create_buffer("OrderReadback").import(readback, RESOURCE_STATE_TRANSFER_DST).finish();
    graph.create_copy_pass("ReadSortedTriangles").read_buffer(triangles).read_buffer(arguments).write_buffer(dst)
        .execute([triangles, arguments, dst](RDGPassContext ctx) {
            const auto buffer = ctx.builder->resolve(dst);
            ctx.command->copy_buffer(ctx.builder->resolve(triangles), 0, buffer, 0, sizeof(expected));
            ctx.command->copy_buffer(ctx.builder->resolve(arguments), 0, buffer, sizeof(expected), sizeof(RHIIndirectCommand));
        }).finish();
    REQUIRE(graph.compile());
    REQUIRE(pass.prepare(*frame, graph, 0));
    backend->get_immediate_command()->submit_pending();
    const auto pool = backend->create_command_pool({backend->get_queue({QUEUE_TYPE_GRAPHICS, 0})});
    REQUIRE(pool);
    const auto command = pool->create_command_list(true);
    const auto fence = backend->create_fence(true);
    REQUIRE((command && fence));
    command->begin_command();
    REQUIRE(graph.execute_compiled(command, 0));
    command->end_command();
    command->execute(fence);
    fence->wait();
    const auto* result = static_cast<const uint32_t*>(readback->map());
    REQUIRE(result);
    CHECK(std::equal(expected.begin(), expected.end(), result));
    const auto* draw = reinterpret_cast<const RHIIndirectCommand*>(result + expected.size());
    CHECK(draw->vertex_count == 18);
    CHECK(draw->instance_count == 1);
    CHECK(draw->first_vertex == 0);
    readback->unmap();
    REQUIRE(output);
    std::vector<uint8_t> pixels(extent.width * extent.height * 4);
    REQUIRE(backend->create_command_context(nullptr)->read_texture(output, pixels.data(), pixels.size()));
    const auto pixel = [&](uint32_t x) {
        Pixel rgba;
        std::copy_n(pixels.data() + (63 * extent.width + x) * 4, 4, rgba.data());
        return rgba;
    };
    CHECK(pixel(16) == cluster_color(0));
    CHECK(pixel(64) == cluster_color(1));
    CHECK(pixel(107) == cluster_color(2));
    CHECK_FALSE(backend->check_debug_messages("Cluster hardware draw order"));
    test_utils::TestContext::reset();
}
