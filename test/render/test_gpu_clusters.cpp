#include "test/test_assertions.h"
#include "test/test_utils.h"
#include "engine/core/utils/path_utils.h"
#include "engine/function/asset/asset_manager.h"
#include "engine/function/render/render_pass/gpu_cluster_pass.h"
#include "engine/function/render/render_resource/mesh.h"
#include "engine/function/render/render_system/render_system.h"
#include "engine/main/engine_context.h"
#include <algorithm>
#include <cereal/archives/binary.hpp>
#include <cmath>
#include <sstream>

namespace {

MeshRef plane(float half_extent, float depth, uint32_t cells, float displacement = 0.0f) {
    std::vector<Vec3> positions;
    std::vector<uint32_t> indices;
    for (uint32_t y = 0; y <= cells; ++y) {
        for (uint32_t x = 0; x <= cells; ++x) {
            const float px = (2.0f * float(x) / float(cells) - 1.0f) * half_extent;
            const float py = (2.0f * float(y) / float(cells) - 1.0f) * half_extent;
            positions.emplace_back(px, py, depth + displacement * std::sin(16.0f * px) * std::sin(18.0f * py));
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
    CHECK_FALSE(cooked_geometry->cluster_lod);
    CHECK(cooked_geometry->packed_triangles == rear_geometry->packed_triangles);
    CHECK(cooked_geometry->vertex_indices == rear_geometry->vertex_indices);

    auto detail_model = Mat4::Identity();
    detail_model.m[3][0] = 0.3f;
    detail_model.m[3][1] = 0.24f;
    std::vector<render::DrawBatch> batches{{.cluster_geometry = front_geometry}, {.cluster_geometry = cooked_geometry},
        {.model_matrix = detail_model, .cluster_geometry = detail_geometry}};
    auto outside_model = Mat4::Identity();
    outside_model.m[3][0] = 30.0f;
    batches.push_back({.model_matrix = outside_model, .cluster_geometry = front_geometry});
    batches.push_back({.cluster_geometry = coplanar_geometry});
    for (uint32_t i = 0; i < batches.size(); ++i) batches[i].object_id = i + 1;
    render::GpuClusterPass pass;
    REQUIRE(pass.init(FORMAT_R8G8B8A8_UNORM, FORMAT_D32_SFLOAT));
    const auto graphics_queue = backend->get_queue({QUEUE_TYPE_GRAPHICS, 0});
    auto pool = backend->create_command_pool({graphics_queue});
    REQUIRE(pool);
    constexpr Extent2D extent{129, 127};
    auto projection = Mat4::Identity();
    projection.m[2][2] = 100.0f / 99.9f;
    projection.m[2][3] = 1.0f;
    projection.m[3][2] = -10.0f / 99.9f;
    projection.m[3][3] = 0.0f;
    const auto detail_id = uint32_t(front_geometry->clusters.size() + cooked_geometry->clusters.size());
    const auto count = detail_id + 3;
    const std::array<uint64_t, 4> frame_ids{0, 1, 2, 4};
    std::array<std::vector<uint8_t>, frame_ids.size()> images;
    for (size_t sample = 0; sample < frame_ids.size(); ++sample) {
        const auto frame_id = frame_ids[sample];
        CAPTURE(frame_id);
        const bool moved = frame_id >= 2;
        auto view = Mat4::Identity();
        if (moved) view.m[3][0] = -1.2f;
        RDGBuilder graph;
        const auto color = graph.create_texture("TemporalColor").extent({extent.width, extent.height, 1})
            .format(FORMAT_R8G8B8A8_UNORM).allow_render_target().finish();
        const auto depth = graph.create_texture("TemporalDepth").extent({extent.width, extent.height, 1})
            .format(FORMAT_D32_SFLOAT).allow_depth_stencil().finish();
        const auto frame = pass.build(graph, batches, view * projection, color, depth, extent, {}, frame_id);
        REQUIRE(frame);
        RHITextureRef output;
        REQUIRE(graph.extract_texture(color, output));
        const uint32_t bytes = count * sizeof(uint32_t);
        const auto states = graph.get_buffer("ClusterVisibilityStates");
        const auto main_dispatch = graph.get_buffer("ClusterSoftwareDispatchMain");
        const auto post_dispatch = graph.get_buffer("ClusterSoftwareDispatchPost");
        const std::array dispatches{main_dispatch, post_dispatch, graph.get_buffer("ClusterCullDispatchMain"),
            graph.get_buffer("ClusterCullDispatchDeferred")};
        const std::array draws{graph.get_buffer("ClusterHardwareDrawMain"), graph.get_buffer("ClusterHardwareDrawPost")};
        using Dispatch = std::array<uint32_t, 3>;
        const auto draw_offset = bytes + sizeof(Dispatch) * dispatches.size();
        auto readback = backend->create_buffer({.size = draw_offset + sizeof(RHIIndirectCommand) * draws.size(),
            .memory_usage = MEMORY_USAGE_GPU_TO_CPU});
        REQUIRE(readback);
        const auto dst = graph.create_buffer("TemporalStatesReadback").import(readback, RESOURCE_STATE_TRANSFER_DST).finish();
        auto copy = graph.create_copy_pass("ReadTemporalStates").read_buffer(states).write_buffer(dst);
        for (const auto dispatch : dispatches) copy.read_buffer(dispatch);
        for (const auto draw : draws) copy.read_buffer(draw);
        copy.execute([states, dispatches, draws, dst, bytes, draw_offset](RDGPassContext ctx) {
                const auto buffer = ctx.builder->resolve(dst);
                ctx.command->copy_buffer(ctx.builder->resolve(states), 0, buffer, 0, bytes);
                for (size_t i = 0; i < dispatches.size(); ++i)
                    ctx.command->copy_buffer(ctx.builder->resolve(dispatches[i]), 0, buffer, bytes + i * sizeof(Dispatch), sizeof(Dispatch));
                for (size_t i = 0; i < draws.size(); ++i)
                    ctx.command->copy_buffer(ctx.builder->resolve(draws[i]), 0, buffer, draw_offset + i * sizeof(RHIIndirectCommand),
                        sizeof(RHIIndirectCommand));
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
        images[sample] = std::move(pixels);
        const auto* values = static_cast<const uint32_t*>(readback->map());
        REQUIRE(values);
        const auto visible_main = uint32_t(std::count(values, values + count, 1u));
        const auto visible_post = uint32_t(std::count(values, values + count, 2u));
        const auto rejected = uint32_t(std::count(values, values + count, 3u));
        const auto groups = [&](size_t index) {
            const auto* args = values + count + index * 3;
            return Dispatch{args[0], args[1], args[2]};
        };
        const auto main_groups = groups(0);
        const auto post_groups = groups(1);
        CHECK((groups(2) == Dispatch{(visible_main + 63) / 64, 1, 1}));
        CHECK((groups(3) == Dispatch{(visible_post + rejected + 63) / 64, 1, 1}));
        const auto* draw = reinterpret_cast<const RHIIndirectCommand*>(values + draw_offset / sizeof(uint32_t));
        CHECK(draw[0].vertex_count == render::CLUSTER_MAX_TRIANGLES * 3);
        CHECK(draw[0].instance_count > 0);
        CHECK(draw[0].instance_count + main_groups[0] == visible_main);
        CHECK(draw[1].instance_count + post_groups[0] == visible_post);
        readback->unmap();
        CHECK((main_groups[0] > 0 && main_groups[0] < count && main_groups[1] == 1 && main_groups[2] == 1));
        CHECK((post_groups[0] < count && post_groups[1] == 1 && post_groups[2] == 1));
        CHECK((post_groups[0] > 0) == (frame_id == 2));
        CHECK(rejected == (frame_id == 1 ? cooked_geometry->clusters.size() : 0));
        CHECK((visible_post > 0) == (frame_id == 2));
    }
    CHECK(images[0] == images[1]);
    CHECK(images[2] == images[3]);
    const auto pixel = [&](uint32_t camera, uint32_t x, uint32_t y) {
        Pixel rgba;
        std::copy_n(images[camera * 2 + 1].data() + (y * extent.width + x) * 4, 4, rgba.data());
        return rgba;
    };
    CHECK(pixel(0, 64, 63) == cluster_color(0));
    CHECK(pixel(0, 77, 53) == cluster_color(detail_id));
    CHECK(pixel(1, 26, 63) == cluster_color(0));
    const auto revealed = pixel(1, 49, 63);
    bool rear_cluster_visible = false;
    for (uint32_t id = 1; id < detail_id; ++id) rear_cluster_visible |= revealed == cluster_color(id);
    CHECK(rear_cluster_visible);
    CHECK_FALSE(backend->check_debug_messages("GPU cluster hybrid raster and moving camera"));

    const auto result_dir = utils::get_engine_path() / "build/test-results/gpu-cluster";
    std::filesystem::create_directories(result_dir);
    CHECK(test_utils::save_screenshot_png((result_dir / "camera-before.png").string(), extent.width, extent.height, images[1]));
    CHECK(test_utils::save_screenshot_png((result_dir / "camera-after.png").string(), extent.width, extent.height, images[2]));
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
    const auto frame = pass.build(graph, batches, projection, color, depth, extent,
        {.software_edge_limit = 12}, 0);
    REQUIRE(frame);
    RHITextureRef output;
    REQUIRE(graph.extract_texture(color, output));
    const auto ranges = graph.get_buffer("ClusterHardwareRangesMain");
    const auto arguments = graph.get_buffer("ClusterHardwareDrawMain");
    constexpr std::array<uint32_t, 6> expected{1, 2, 2, 2, 0, 2};
    auto readback = backend->create_buffer({
        .size = sizeof(expected) + sizeof(RHIIndirectCommand), .memory_usage = MEMORY_USAGE_GPU_TO_CPU});
    REQUIRE(readback);
    const auto dst = graph.create_buffer("OrderReadback").import(readback, RESOURCE_STATE_TRANSFER_DST).finish();
    graph.create_copy_pass("ReadSortedRanges").read_buffer(ranges).read_buffer(arguments).write_buffer(dst)
        .execute([ranges, arguments, dst](RDGPassContext ctx) {
            const auto buffer = ctx.builder->resolve(dst);
            ctx.command->copy_buffer(ctx.builder->resolve(ranges), 0, buffer, 0, sizeof(expected));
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
    CHECK(draw->vertex_count == render::CLUSTER_MAX_TRIANGLES * 3);
    CHECK(draw->instance_count == batches.size());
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

TEST_CASE("Cooked Cluster LOD selects fewer triangles with distance and keeps the surface visible", "[render][gpu_clusters][dx12][asset_pack]") {
    test_utils::TestContext::reset();
    const auto backend = EngineContext::rhi();
    if (!backend->supports_int64_buffer_atomics()) SKIP("Shader Model 6.6 buffer int64 atomics required");
    backend->check_debug_messages();
    const auto mesh = plane(1.0f, 2.0f, 64, 0.12f);
    const auto flat = mesh->prepare_cluster_geometry();
    REQUIRE(flat);
    REQUIRE_FALSE(flat->cluster_lod);
    const auto project = test_utils::TestContext::project_dir();
    const auto pack = project / "cluster-lod.assetpack";
    const std::string mesh_path = "/Game/cluster_lod/mesh.binasset";
    auto* assets = EngineContext::asset();
    assets->save_asset(mesh, mesh_path);
    REQUIRE(assets->cook_game_pack(mesh_path, pack));
    AssetManager runtime;
    runtime.init(project / "cluster_lod_runtime", pack);
    REQUIRE(runtime.uses_game_pack());
    const auto cooked = runtime.load_asset<Mesh>(mesh_path);
    REQUIRE(cooked);
    CHECK(cooked->get_uid() == mesh->get_uid());
    const auto source = cooked->prepare_cluster_geometry();
    REQUIRE(source);
    const auto& hierarchy = source->cluster_lod;
    REQUIRE(hierarchy);
    CHECK(source->packed_triangles == flat->packed_triangles);
    const auto count = hierarchy->clusters.size();
    render::GpuClusterPass pass;
    REQUIRE(pass.init(FORMAT_R8G8B8A8_UNORM, FORMAT_D32_SFLOAT));
    const auto pool = backend->create_command_pool({backend->get_queue({QUEUE_TYPE_GRAPHICS, 0})});
    REQUIRE(pool);
    constexpr Extent2D extent{256, 256};
    auto projection = Mat4::Identity();
    projection.m[2][2] = 100.0f / 99.9f;
    projection.m[2][3] = 1.0f;
    projection.m[3][2] = -10.0f / 99.9f;
    projection.m[3][3] = 0.0f;
    std::array<uint32_t, 2> selected_triangles{};
    for (uint32_t camera = 0; camera < 2; ++camera) {
        CAPTURE(camera);
        auto view = Mat4::Identity();
        view.m[3][2] = camera ? 30.0f : 0.0f;
        const std::array batches{render::DrawBatch{.object_id = 1, .cluster_geometry = source}};
        RDGBuilder graph;
        const auto color = graph.create_texture("LodColor").extent({extent.width, extent.height, 1})
            .format(FORMAT_R8G8B8A8_UNORM).allow_render_target().finish();
        const auto depth = graph.create_texture("LodDepth").extent({extent.width, extent.height, 1})
            .format(FORMAT_D32_SFLOAT).allow_depth_stencil().finish();
        const auto frame = pass.build(graph, batches, view * projection, color, depth, extent,
            {.lod_pixel_error = 0.1f}, camera);
        REQUIRE(frame);
        RHITextureRef output;
        REQUIRE(graph.extract_texture(color, output));
        const auto states = graph.get_buffer("ClusterVisibilityStates");
        const auto bytes = uint32_t(count * sizeof(uint32_t));
        const auto readback = backend->create_buffer({.size = bytes, .memory_usage = MEMORY_USAGE_GPU_TO_CPU});
        REQUIRE(readback);
        const auto dst = graph.create_buffer("LodReadback").import(readback, RESOURCE_STATE_TRANSFER_DST).finish();
        graph.create_copy_pass("ReadLodSelection").read_buffer(states).write_buffer(dst).execute([states, dst, bytes](RDGPassContext ctx) {
            ctx.command->copy_buffer(ctx.builder->resolve(states), 0, ctx.builder->resolve(dst), 0, bytes);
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
        const auto* values = static_cast<const uint32_t*>(readback->map());
        REQUIRE(values);
        for (size_t i = 0; i < count; ++i) {
            if (values[i] == 1 || values[i] == 2) selected_triangles[camera] += hierarchy->clusters[i].triangle_count;
        }
        readback->unmap();
        REQUIRE(output);
        std::vector<uint8_t> pixels(extent.width * extent.height * 4);
        REQUIRE(backend->create_command_context(nullptr)->read_texture(output, pixels.data(), pixels.size()));
        bool covered = true;
        for (uint32_t y = 126; y <= 129; ++y) {
            for (uint32_t x = 126; x <= 129; ++x) {
                const auto offset = (y * extent.width + x) * 4;
                covered &= (pixels[offset] | pixels[offset + 1] | pixels[offset + 2]) != 0;
            }
        }
        CHECK(covered);
    }
    CAPTURE(selected_triangles);
    CHECK((selected_triangles[1] > 0 && selected_triangles[1] < selected_triangles[0]));
    CHECK_FALSE(backend->check_debug_messages("Dynamic Cluster LOD"));
    test_utils::TestContext::reset();
}
