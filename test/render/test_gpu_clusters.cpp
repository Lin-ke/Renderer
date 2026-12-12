#include "test/test_assertions.h"
#include "test/test_utils.h"
#include "engine/core/utils/path_utils.h"
#include "engine/core/utils/profile_session.h"
#include "engine/function/asset/asset_manager.h"
#include "engine/function/render/render_pass/draw_material.h"
#include "engine/function/render/render_pass/gpu_cluster_pass.h"
#include "engine/function/render/render_pass/hi_z_pyramid.h"
#include "engine/function/render/render_resource/mesh.h"
#include "engine/function/render/render_system/render_system.h"
#include "engine/main/engine_context.h"
#include <algorithm>
#include <bit>
#include <catch2/catch_approx.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <cereal/archives/binary.hpp>
#include <cmath>
#include <optional>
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
using Dispatch = std::array<uint32_t, 3>;

struct IndexedMainArguments {
    RHIIndexedIndirectCommand draw;
    Dispatch dispatch;
    uint32_t draw_count;
};
static_assert(sizeof(IndexedMainArguments) == 9 * sizeof(uint32_t));

std::optional<RDGBufferHandle> indexed_main_arguments(RDGBuilder& graph) {
    if (const auto node = graph.get_blackboard().buffer("ClusterIndexedMainArgs")) return node->get_handle();
    return std::nullopt;
}

std::shared_ptr<render::DrawMaterial> cluster_material(Pixel color) {
    auto material = std::make_shared<render::DrawMaterial>();
    material->pass_mask = PASS_MASK_DEFERRED_PASS;
    material->pbr.emplace();
    material->pbr->albedo = Vec4(color[0], color[1], color[2], color[3]) / 255.0f;
    return material;
}

}

TEST_CASE("Hardware and software clusters share visibility and stay stable under Hi-Z during camera motion", "[render][gpu_clusters][dx12]") {
    test_utils::TestContext::reset();
    auto backend = EngineContext::rhi();
    if (!backend->supports_int64_buffer_atomics() || !backend->supports_direct_resource_indexing())
        SKIP("Shader Model 6.6 buffer atomics and directly indexed textures required");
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
    constexpr Pixel front_color{255, 0, 0, 255}, rear_color{0, 255, 0, 255}, detail_color{0, 0, 255, 255};
    const auto front_material = cluster_material(front_color);
    std::vector<render::DrawBatch> batches{
        {.material_snapshot = front_material, .cluster_geometry = front_geometry},
        {.material_snapshot = cluster_material(rear_color), .cluster_geometry = cooked_geometry},
        {.model_matrix = detail_model, .material_snapshot = cluster_material(detail_color), .cluster_geometry = detail_geometry}};
    auto outside_model = Mat4::Identity();
    outside_model.m[3][0] = 3.0f;
    batches.push_back({.model_matrix = outside_model, .material_snapshot = front_material, .cluster_geometry = front_geometry});
    batches.push_back({.material_snapshot = cluster_material({255, 0, 255, 255}), .cluster_geometry = coplanar_geometry});
    for (uint32_t i = 0; i < batches.size(); ++i) batches[i].object_id = i + 1;
    render::GpuClusterPass pass;
    REQUIRE(pass.init(FORMAT_D32_SFLOAT));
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
        render::GBufferOutputHandles gbuffer;
        const auto depth = graph.create_texture("TemporalDepth").extent({extent.width, extent.height, 1})
            .format(FORMAT_D32_SFLOAT).allow_depth_stencil().finish();
        const auto frame = pass.build(graph, batches, view * projection, depth, extent, gbuffer,
            {}, frame_id);
        REQUIRE(frame);
        RHITextureRef output;
        REQUIRE(graph.extract_texture(gbuffer.albedo_ao, output));
        const uint32_t bytes = count * sizeof(uint32_t);
        const auto states = graph.get_buffer("ClusterVisibilityStates");
        const auto main_dispatch = graph.get_buffer("ClusterSoftwareDispatchMain");
        const auto post_dispatch = graph.get_buffer("ClusterSoftwareDispatchPost");
        const std::array dispatches{main_dispatch, post_dispatch, graph.get_buffer("ClusterCullDispatchMain"),
            graph.get_buffer("ClusterCullDispatchDeferred")};
        const std::array draws{graph.get_buffer("ClusterHardwareDrawMain"), graph.get_buffer("ClusterHardwareDrawPost")};
        const auto indexed_main = indexed_main_arguments(graph);
        const auto history_dispatch_offset = bytes + sizeof(Dispatch) * dispatches.size();
        const auto draw_offset = history_dispatch_offset + sizeof(Dispatch);
        const auto indexed_offset = draw_offset + sizeof(RHIIndirectCommand) * draws.size();
        auto readback = backend->create_buffer({.size = indexed_offset + (indexed_main ? sizeof(IndexedMainArguments) : 0),
            .memory_usage = MEMORY_USAGE_GPU_TO_CPU});
        REQUIRE(readback);
        const auto dst = graph.create_buffer("TemporalStatesReadback").import(readback, RESOURCE_STATE_TRANSFER_DST).finish();
        auto copy = graph.create_copy_pass("ReadTemporalStates").read_buffer(states).write_buffer(dst);
        for (const auto dispatch : dispatches) copy.read_buffer(dispatch);
        for (const auto draw : draws) copy.read_buffer(draw);
        if (indexed_main) copy.read_buffer(*indexed_main);
        copy.execute([states, dispatches, post_dispatch, draws, indexed_main, dst, bytes, history_dispatch_offset,
                      draw_offset, indexed_offset](RDGPassContext ctx) {
                const auto buffer = ctx.execution->resolve(dst);
                ctx.command->copy_buffer(ctx.execution->resolve(states), 0, buffer, 0, bytes);
                for (size_t i = 0; i < dispatches.size(); ++i)
                    ctx.command->copy_buffer(ctx.execution->resolve(dispatches[i]), 0, buffer, bytes + i * sizeof(Dispatch), sizeof(Dispatch));
                ctx.command->copy_buffer(ctx.execution->resolve(post_dispatch), sizeof(Dispatch), buffer,
                    history_dispatch_offset, sizeof(Dispatch));
                for (size_t i = 0; i < draws.size(); ++i)
                    ctx.command->copy_buffer(ctx.execution->resolve(draws[i]), 0, buffer, draw_offset + i * sizeof(RHIIndirectCommand),
                        sizeof(RHIIndirectCommand));
                if (indexed_main)
                    ctx.command->copy_buffer(ctx.execution->resolve(*indexed_main), 0, buffer,
                        indexed_offset, sizeof(IndexedMainArguments));
            }).finish();
        REQUIRE(graph.compile());
        RDGExecution execution(graph, 0);
        REQUIRE(pass.prepare(*frame, execution, 0));
        backend->get_immediate_command()->submit_pending();
        const auto command = pool->create_command_list(true);
        const auto fence = backend->create_fence(true);
        REQUIRE((command && fence));
        command->begin_command();
        REQUIRE(execution.prepare_pipeline([&](uint32_t) { return command; }, false));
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
        CHECK(values[detail_id + 1] == (moved ? 1u : 0u));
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
        const Dispatch active_history_groups{(extent.width + 15) / 16, (extent.height + 15) / 16, 1};
        CHECK(groups(dispatches.size()) == (visible_post > 0 ? active_history_groups : Dispatch{}));
        const auto* draw = reinterpret_cast<const RHIIndirectCommand*>(values + draw_offset / sizeof(uint32_t));
        CHECK(draw[0].vertex_count == render::CLUSTER_MAX_TRIANGLES * 3);
        if (indexed_main) {
            const auto* indexed = reinterpret_cast<const IndexedMainArguments*>(values + indexed_offset / sizeof(uint32_t));
            CHECK(draw[0].instance_count == 0);
            CHECK(indexed->draw.index_count > 0);
            CHECK(indexed->dispatch[0] + main_groups[0] == visible_main);
            CHECK(indexed->draw_count == 1);
        } else {
            CHECK(draw[0].instance_count > 0);
            CHECK(draw[0].instance_count + main_groups[0] == visible_main);
        }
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
    CHECK(pixel(0, 64, 63) == front_color);
    CHECK(pixel(0, 77, 53) == detail_color);
    CHECK(pixel(1, 26, 63) == front_color);
    CHECK(pixel(0, 112, 63) == Pixel{0, 0, 0, 255});
    CHECK(pixel(1, 112, 63) == front_color);
    CHECK(pixel(1, 49, 63) == rear_color);
    CHECK_FALSE(backend->check_debug_messages("GPU cluster hybrid raster and moving camera"));

    const auto result_dir = utils::get_engine_path() / "build/test-results/gpu-cluster";
    std::filesystem::create_directories(result_dir);
    CHECK(test_utils::save_screenshot_png((result_dir / "camera-before.png").string(), extent.width, extent.height, images[1]));
    CHECK(test_utils::save_screenshot_png((result_dir / "camera-after.png").string(), extent.width, extent.height, images[2]));
    test_utils::TestContext::reset();
}

TEST_CASE("Cluster hardware indirect draws prioritize near depth", "[render][gpu_clusters][dx12]") {
    test_utils::TestContext::reset();
    auto backend = EngineContext::rhi();
    if (!backend->supports_int64_buffer_atomics() || !backend->supports_direct_resource_indexing())
        SKIP("Shader Model 6.6 buffer atomics and directly indexed textures required");
    backend->check_debug_messages();
    auto far_left = Mat4::Identity();
    far_left.m[3][0] = -3.25f;
    auto near_right = Mat4::Identity();
    near_right.m[3][0] = 1.32f;
    constexpr Pixel far_color{255, 0, 0, 255}, near_color{0, 255, 0, 255}, right_color{0, 0, 255, 255};
    const std::array markers{
        render::DrawBatch{.model_matrix = far_left, .material_snapshot = cluster_material(far_color), .cluster_geometry = plane(1.55f, 5.0f, 7)->prepare_cluster_geometry()},
        render::DrawBatch{.material_snapshot = cluster_material(near_color), .cluster_geometry = plane(0.8f, 2.0f, 5)->prepare_cluster_geometry()},
        render::DrawBatch{.model_matrix = near_right, .material_snapshot = cluster_material(right_color), .cluster_geometry = plane(0.31f, 2.0f, 6)->prepare_cluster_geometry()},
    };
    REQUIRE(std::ranges::all_of(markers, [](const auto& batch) {
        return batch.cluster_geometry && batch.cluster_geometry->clusters.size() == 1;
    }));
    auto filler_model = Mat4::Identity();
    filler_model.m[3][0] = -0.86f;
    filler_model.m[3][1] = 0.65f;
    constexpr Pixel filler_color{255, 0, 255, 255};
    const auto filler_geometry = plane(0.10f, 1.25f, 1)->prepare_cluster_geometry();
    REQUIRE((filler_geometry && filler_geometry->clusters.size() == 1));
    const render::DrawBatch filler{.model_matrix = filler_model, .material_snapshot = cluster_material(filler_color),
        .cluster_geometry = filler_geometry};
    render::GpuClusterPass pass;
    REQUIRE(pass.init(FORMAT_D32_SFLOAT));
    const auto pool = backend->create_command_pool({backend->get_queue({QUEUE_TYPE_GRAPHICS, 0})});
    REQUIRE(pool);
    constexpr Extent2D extent{129, 127};
    auto projection = Mat4::Identity();
    projection.m[2][2] = 100.0f / 99.9f;
    projection.m[2][3] = 1.0f;
    projection.m[3][2] = -10.0f / 99.9f;
    projection.m[3][3] = 0.0f;
    constexpr std::array<uint32_t, 6> expected{1, 50, 2, 72, 0, 98};
    constexpr uint32_t compact_capacity = 8192;
    constexpr auto indexed_offset = sizeof(expected) + sizeof(RHIIndirectCommand);
    bool supports_compact = false;
    for (const uint32_t range_count : {3u, 129u, compact_capacity, compact_capacity + 1}) {
        if (range_count != markers.size() && !supports_compact) break;
        CAPTURE(range_count);
        const auto filler_count = range_count - uint32_t(markers.size());
        std::vector<render::DrawBatch> batches(markers.begin(), markers.end());
        batches.resize(range_count, filler);
        RDGBuilder graph;
        render::GBufferOutputHandles gbuffer;
        const auto depth = graph.create_texture("OrderDepth").extent({extent.width, extent.height, 1})
            .format(FORMAT_D32_SFLOAT).allow_depth_stencil().finish();
        const auto frame = pass.build(graph, batches, projection, depth, extent, gbuffer,
            {.software_edge_limit = 1}, 0);
        REQUIRE(frame);
        const auto indexed_main = indexed_main_arguments(graph);
        if (range_count == markers.size()) supports_compact = indexed_main.has_value();
        else REQUIRE(indexed_main);
        RHITextureRef output;
        REQUIRE(graph.extract_texture(gbuffer.albedo_ao, output));
        const auto ranges = graph.get_buffer("ClusterHardwareRangesMain");
        const auto arguments = graph.get_buffer("ClusterHardwareDrawMain");
        const auto readback = backend->create_buffer({
            .size = indexed_offset + (indexed_main ? sizeof(IndexedMainArguments) : 0), .memory_usage = MEMORY_USAGE_GPU_TO_CPU});
        REQUIRE(readback);
        const auto dst = graph.create_buffer("OrderReadback").import(readback, RESOURCE_STATE_TRANSFER_DST).finish();
        auto copy = graph.create_copy_pass("ReadSortedRanges").read_buffer(ranges).read_buffer(arguments).write_buffer(dst);
        if (indexed_main) copy.read_buffer(*indexed_main);
        copy.execute([ranges, arguments, indexed_main, dst, filler_count](RDGPassContext ctx) {
            const auto buffer = ctx.execution->resolve(dst);
            // Nearer fillers sort before the three colored markers and place the far marker beyond the prefix boundary.
            ctx.command->copy_buffer(ctx.execution->resolve(ranges), uint64_t(filler_count) * 2 * sizeof(uint32_t),
                buffer, 0, sizeof(expected));
            ctx.command->copy_buffer(ctx.execution->resolve(arguments), 0, buffer, sizeof(expected), sizeof(RHIIndirectCommand));
            if (indexed_main)
                ctx.command->copy_buffer(ctx.execution->resolve(*indexed_main), 0, buffer, indexed_offset, sizeof(IndexedMainArguments));
        }).finish();
        REQUIRE(graph.compile());
        RDGExecution execution(graph, 0);
        REQUIRE(pass.prepare(*frame, execution, 0));
        backend->get_immediate_command()->submit_pending();
        const auto command = pool->create_command_list(true);
        const auto fence = backend->create_fence(true);
        REQUIRE((command && fence));
        command->begin_command();
        REQUIRE(execution.prepare_pipeline([&](uint32_t) { return command; }, false));
        command->end_command();
        command->execute(fence);
        fence->wait();

        const auto* result = static_cast<const uint32_t*>(readback->map());
        REQUIRE(result);
        CHECK(std::equal(expected.begin(), expected.end(), result));
        const auto* draw = reinterpret_cast<const RHIIndirectCommand*>(result + expected.size());
        const bool use_compact = indexed_main && range_count <= compact_capacity;
        CHECK(draw->vertex_count == render::CLUSTER_MAX_TRIANGLES * 3);
        CHECK(draw->instance_count == (use_compact ? 0 : range_count));
        CHECK(draw->first_vertex == 0);
        CHECK(draw->first_instance == 0);
        if (indexed_main) {
            const auto* indexed = reinterpret_cast<const IndexedMainArguments*>(result + indexed_offset / sizeof(uint32_t));
            const uint32_t triangles = expected[1] + expected[3] + expected[5] +
                filler_count * filler_geometry->clusters[0].triangle_count;
            CHECK(indexed->draw.index_count == (use_compact ? 3 * triangles : 0));
            CHECK(indexed->draw.instance_count == 1);
            CHECK(indexed->draw.first_index == 0);
            CHECK(indexed->draw.vertex_offset == 0);
            CHECK(indexed->draw.first_instance == 0);
            CHECK((indexed->dispatch == Dispatch{use_compact ? range_count : 0, 1, 1}));
            CHECK(indexed->draw_count == uint32_t(use_compact));
        }
        readback->unmap();

        REQUIRE(output);
        std::vector<uint8_t> pixels(extent.width * extent.height * 4);
        REQUIRE(backend->create_command_context(nullptr)->read_texture(output, pixels.data(), pixels.size()));
        const auto pixel = [&](uint32_t x, uint32_t y) {
            Pixel rgba;
            std::copy_n(pixels.data() + (y * extent.width + x) * 4, 4, rgba.data());
            return rgba;
        };
        CHECK(pixel(16, 63) == far_color);
        CHECK(pixel(64, 63) == near_color);
        CHECK(pixel(107, 63) == right_color);
        if (filler_count) CHECK(pixel(20, 30) == filler_color);
    }
    CHECK_FALSE(backend->check_debug_messages("Cluster hardware draw order"));
    test_utils::TestContext::reset();
}

TEST_CASE("Cooked Cluster LOD selects fewer triangles with distance and keeps the surface visible", "[render][gpu_clusters][dx12][asset_pack]") {
    test_utils::TestContext::reset();
    const auto backend = EngineContext::rhi();
    if (!backend->supports_int64_buffer_atomics() || !backend->supports_direct_resource_indexing())
        SKIP("Shader Model 6.6 buffer atomics and directly indexed textures required");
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
    REQUIRE(pass.init(FORMAT_D32_SFLOAT));
    const auto pool = backend->create_command_pool({backend->get_queue({QUEUE_TYPE_GRAPHICS, 0})});
    REQUIRE(pool);
    constexpr Extent2D extent{256, 256};
    auto projection = Mat4::Identity();
    projection.m[2][2] = 100.0f / 99.9f;
    projection.m[2][3] = 1.0f;
    projection.m[3][2] = -10.0f / 99.9f;
    projection.m[3][3] = 0.0f;
    std::array<uint32_t, 2> selected_triangles{};
    const auto material = cluster_material({255, 255, 255, 255});
    for (uint32_t camera = 0; camera < 2; ++camera) {
        CAPTURE(camera);
        auto view = Mat4::Identity();
        view.m[3][2] = camera ? 30.0f : 0.0f;
        const std::array batches{render::DrawBatch{.object_id = 1, .material_snapshot = material, .cluster_geometry = source}};
        RDGBuilder graph;
        render::GBufferOutputHandles gbuffer;
        const auto depth = graph.create_texture("LodDepth").extent({extent.width, extent.height, 1})
            .format(FORMAT_D32_SFLOAT).allow_depth_stencil().finish();
        const auto frame = pass.build(graph, batches, view * projection, depth, extent, gbuffer,
            {.lod_pixel_error = 0.1f}, camera);
        REQUIRE(frame);
        RHITextureRef output;
        REQUIRE(graph.extract_texture(gbuffer.albedo_ao, output));
        const auto states = graph.get_buffer("ClusterVisibilityStates");
        const auto bytes = uint32_t(count * sizeof(uint32_t));
        const auto readback = backend->create_buffer({.size = bytes, .memory_usage = MEMORY_USAGE_GPU_TO_CPU});
        REQUIRE(readback);
        const auto dst = graph.create_buffer("LodReadback").import(readback, RESOURCE_STATE_TRANSFER_DST).finish();
        graph.create_copy_pass("ReadLodSelection").read_buffer(states).write_buffer(dst).execute([states, dst, bytes](RDGPassContext ctx) {
            ctx.command->copy_buffer(ctx.execution->resolve(states), 0, ctx.execution->resolve(dst), 0, bytes);
        }).finish();
        REQUIRE(graph.compile());
        RDGExecution execution(graph, 0);
        REQUIRE(pass.prepare(*frame, execution, 0));
        backend->get_immediate_command()->submit_pending();
        const auto command = pool->create_command_list(true);
        const auto fence = backend->create_fence(true);
        REQUIRE((command && fence));
        command->begin_command();
        REQUIRE(execution.prepare_pipeline([&](uint32_t) { return command; }, false));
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

TEST_CASE("Cluster visibility resolves hardware and software materials into the same GBuffer", "[render][gpu_clusters][dx12]") {
    test_utils::TestContext::reset();
    const auto backend = EngineContext::rhi();
    if (!backend->supports_int64_buffer_atomics() || !backend->supports_direct_resource_indexing())
        SKIP("Shader Model 6.6 buffer atomics and directly indexed textures required");
    backend->check_debug_messages();
    render::GpuClusterPass pass;
    REQUIRE(pass.init(FORMAT_D32_SFLOAT));
    REQUIRE(pass.supports_shading());
    auto red = std::make_shared<render::DrawMaterial>();
    red->pass_mask = PASS_MASK_DEFERRED_PASS;
    red->pbr.emplace();
    red->pbr->albedo = Vec4(1, 0, 0, 1);
    auto green = std::make_shared<render::DrawMaterial>(*red);
    green->pbr->albedo = Vec4(0, 1, 0, 1);
    auto left = Mat4::Identity();
    left.m[3][0] = -0.6f;
    auto right = Mat4::Identity();
    right.m[3][0] = 0.5f;
    const std::array batches{
        render::DrawBatch{.model_matrix = left, .material_snapshot = red,
            .cluster_geometry = plane(0.55f, 2.0f, 1)->prepare_cluster_geometry()},
        render::DrawBatch{.model_matrix = right, .material_snapshot = green,
            .cluster_geometry = plane(0.06f, 1.5f, 1)->prepare_cluster_geometry()},
    };
    auto projection = Mat4::Identity();
    projection.m[2][2] = 100.0f / 99.9f;
    projection.m[2][3] = 1.0f;
    projection.m[3][2] = -10.0f / 99.9f;
    projection.m[3][3] = 0.0f;
    constexpr Extent2D extent{129, 127};
    RDGBuilder graph;
    const auto depth = graph.create_texture("MaterialDepth").extent({extent.width, extent.height, 1})
        .format(FORMAT_D32_SFLOAT).allow_depth_stencil().finish();
    render::GBufferOutputHandles gbuffer;
    const auto frame = pass.build(graph, batches, projection, depth, extent, gbuffer, {}, 0);
    REQUIRE(frame);
    RHITextureRef output;
    REQUIRE(graph.extract_texture(gbuffer.albedo_ao, output));
    REQUIRE(graph.compile());
    RDGExecution execution(graph, 0);
    REQUIRE(pass.prepare(*frame, execution, 0));
    backend->get_immediate_command()->submit_pending();
    const auto pool = backend->create_command_pool({backend->get_queue({QUEUE_TYPE_GRAPHICS, 0})});
    REQUIRE(pool);
    const auto command = pool->create_command_list(true);
    const auto fence = backend->create_fence(true);
    REQUIRE((command && fence));
    command->begin_command();
    REQUIRE(execution.prepare_pipeline([&](uint32_t) { return command; }, false));
    command->end_command();
    command->execute(fence);
    fence->wait();
    const auto readback = backend->create_command_context(nullptr);
    std::vector<uint8_t> pixels(extent.width * extent.height * 4);
    REQUIRE(readback->read_texture(output, pixels.data(), pixels.size()));
    const auto pixel = [&](uint32_t x) {
        Pixel rgba;
        std::copy_n(pixels.data() + (63 * extent.width + x) * 4, 4, rgba.data());
        return rgba;
    };
    CHECK(pixel(45) == Pixel{255, 0, 0, 255});
    CHECK(pixel(86) == Pixel{0, 255, 0, 255});
    CHECK(pixel(1) == Pixel{0, 0, 0, 255});
    CHECK_FALSE(backend->check_debug_messages("Cluster material resolve"));
    test_utils::TestContext::reset();
}

TEST_CASE("Renderer defaults to Cluster and draws incompatible batches into the same GBuffer", "[render][gpu_clusters][dx12]") {
    test_utils::TestContext::reset();
    auto* renderer = EngineContext::render_system();
    if (!renderer->supports_cluster_raster()) SKIP("Cluster rendering is unavailable");
    const auto backend = EngineContext::rhi();
    backend->check_debug_messages();

    const auto mesh = Mesh::Create({{-0.2f, -0.2f, 0.5f}, {0.2f, -0.2f, 0.5f}, {0.2f, 0.2f, 0.5f}, {-0.2f, 0.2f, 0.5f}},
        std::vector<Vec3>(4, Vec3(0, 0, 1)), std::vector<Vec4>(4, Vec4(1, 0, 0, 1)), std::vector<Vec2>(4, Vec2(0, 0)),
        {0, 1, 2, 0, 2, 3});
    const auto geometry = mesh->prepare_cluster_geometry();
    REQUIRE((geometry && mesh->get_vertex_buffer() && mesh->get_index_buffer()));

    constexpr Pixel red{255, 0, 0, 255}, green{0, 255, 0, 255}, black{0, 0, 0, 255};
    auto fallback_material = cluster_material(green);
    fallback_material->cull_mode = CULL_MODE_NONE;
    auto left = Mat4::Identity(), right = Mat4::Identity();
    left.m[3][0] = -0.5f;
    right.m[3][0] = 0.5f;
    const auto& vertices = mesh->get_vertex_buffer();
    auto packet = renderer->make_render_packet(nullptr, nullptr, 0);
    packet.camera = RenderCamera{Mat4::Identity(), Mat4::Identity(), Vec3::Zero(), 0.1f, 1.0f};
    packet.depth_prepass = packet.npr = false;
    packet.instances = {
        {.object_id = 1, .model_matrix = left, .inv_model_matrix = left.inverse(), .material_snapshot = cluster_material(red),
            .cluster_geometry = geometry},
        {.object_id = 2, .vertex_buffer = vertices->position_buffer_, .normal_buffer = vertices->normal_buffer_,
            .tangent_buffer = vertices->tangent_buffer_, .texcoord_buffer = vertices->tex_coord_buffer_,
            .index_buffer = mesh->get_index_buffer()->buffer_, .index_count = mesh->get_index_count(),
            .model_matrix = right, .inv_model_matrix = right.inverse(), .bounds = mesh->get_bounding_box(),
            .material_snapshot = fallback_material, .cluster_geometry = geometry},
    };

    RHITextureRef output;
    bool exported = false;
    renderer->set_custom_rdg_build_func([&](RDGBuilder& graph, const RenderPacket&) {
        exported = graph.extract_texture(graph.get_texture("GBuffer_AlbedoAO"), output);
    });
    auto frame = renderer->build_frame(packet);
    renderer->clear_custom_rdg_build_func();
    REQUIRE((frame && exported));
    packet.instances.clear();
    REQUIRE(renderer->execute_frame(std::move(*frame)));
    renderer->wait_for_gpu();
    REQUIRE(output);
    const auto extent = output->get_info().extent;
    std::vector<uint8_t> pixels(extent.width * extent.height * 4);
    REQUIRE(backend->create_command_context(nullptr)->read_texture(output, pixels.data(), pixels.size()));
    const auto sample = [&](uint32_t x) {
        Pixel color;
        std::copy_n(pixels.data() + (extent.height / 2 * extent.width + x) * 4, 4, color.data());
        return color;
    };
    CHECK(sample(extent.width / 4) == red);
    CHECK(sample(extent.width / 2) == black);
    CHECK(sample(3 * extent.width / 4) == green);
    CHECK_FALSE(backend->check_debug_messages("Default Cluster renderer with GBuffer fallback"));
    test_utils::TestContext::reset();
}

TEST_CASE("Fallback GBuffer Hi-Z skips hidden draws and preserves partial and equal-depth coverage",
    "[render][gpu_clusters][fallback_gbuffer_hiz][dx12]") {
    test_utils::TestContext::reset();
    const auto backend = EngineContext::rhi();
    if (!backend->supports_int64_buffer_atomics() || !backend->supports_direct_resource_indexing())
        SKIP("Shader Model 6.6 buffer atomics and directly indexed textures required");
    backend->check_debug_messages();

    const auto mesh = Mesh::Create({{-0.25f, -0.25f, 0.375f}, {0.25f, -0.25f, 0.375f},
        {0.25f, 0.25f, 0.375f}, {-0.25f, 0.25f, 0.375f}},
        std::vector<Vec3>(4, Vec3(0, 0, 1)), std::vector<Vec4>(4, Vec4(1, 0, 0, 1)),
        std::vector<Vec2>(4, Vec2(0, 0)), {0, 1, 2, 0, 2, 3});
    const auto geometry = mesh->prepare_cluster_geometry();
    const auto vertices = mesh->get_vertex_buffer();
    const auto indices = mesh->get_index_buffer();
    REQUIRE((geometry && vertices && indices));
    const auto transform = [](float scale, float x, float y, float z) {
        auto model = Mat4::Identity();
        model.m[0][0] = model.m[1][1] = scale;
        model.m[3][0] = x;
        model.m[3][1] = y;
        model.m[3][2] = z;
        return model;
    };

    constexpr Pixel red{255, 0, 0, 255}, yellow{255, 255, 0, 255}, green{0, 255, 0, 255},
        blue{0, 0, 255, 255}, black{0, 0, 0, 255};
    const auto occluder_model = transform(2.0f, -0.25f, 0.0f, 0.0f);
    const render::DrawBatch occluder{.object_id = 1, .model_matrix = occluder_model,
        .inv_model_matrix = occluder_model.inverse(), .bounds = mesh->get_bounding_box(),
        .material_snapshot = cluster_material(red), .cluster_geometry = geometry};
    const auto make_fallback = [&](uint32_t object_id, const Mat4& model, Pixel color) {
        auto material = cluster_material(color);
        material->cull_mode = CULL_MODE_NONE;
        return render::DrawBatch{.object_id = object_id, .vertex_buffer = vertices->position_buffer_,
            .normal_buffer = vertices->normal_buffer_, .tangent_buffer = vertices->tangent_buffer_,
            .texcoord_buffer = vertices->tex_coord_buffer_, .index_buffer = indices->buffer_,
            .index_count = mesh->get_index_count(), .model_matrix = model, .inv_model_matrix = model.inverse(),
            .bounds = mesh->get_bounding_box(), .material_snapshot = material, .cluster_geometry = geometry};
    };
    const std::vector<render::DrawBatch> fallback{
        make_fallback(2, transform(0.25f, -0.375f, -0.125f, 0.25f), yellow),
        make_fallback(3, transform(1.0f, 0.375f, -0.125f, 0.25f), green),
        make_fallback(4, transform(0.25f, -0.25f, 0.25f, 0.0f), blue),
    };

    render::GpuClusterPass cluster;
    REQUIRE(cluster.init(FORMAT_D32_SFLOAT));
    render::GBufferPass gbuffer_pass;
    gbuffer_pass.init();
    REQUIRE(gbuffer_pass.is_ready());
    gbuffer_pass.set_per_frame_data(Mat4::Identity(), Mat4::Identity(), Vec3::Zero());
    constexpr Extent2D extent{64, 64};
    RDGBuilder graph;
    const auto depth = graph.create_texture("FallbackDepth").extent({extent.width, extent.height, 1})
        .format(FORMAT_D32_SFLOAT).allow_depth_stencil().finish();
    render::GBufferOutputHandles gbuffer;
    const auto frame = cluster.build(graph, std::span(&occluder, 1), Mat4::Identity(), depth, extent, gbuffer,
        {.software_edge_limit = 1}, 0);
    REQUIRE(frame);
    const auto resolved = gbuffer_pass.build(graph, depth, fallback, &gbuffer);
    REQUIRE(resolved);

    constexpr size_t pixel_count = extent.width * extent.height;
    constexpr size_t color_bytes = pixel_count * sizeof(Pixel);
    const auto readback = graph.create_buffer("FallbackGBufferReadback").size(color_bytes + pixel_count * sizeof(float))
        .memory_usage(MEMORY_USAGE_GPU_TO_CPU).finish();
    constexpr TextureSubresourceLayers color_layer{TEXTURE_ASPECT_COLOR, 0, 0, 1};
    constexpr TextureSubresourceLayers depth_layer{TEXTURE_ASPECT_DEPTH, 0, 0, 1};
    graph.create_copy_pass("ReadFallbackGBuffer").from(resolved->albedo_ao, color_layer).from(resolved->depth, depth_layer)
        .write_buffer(readback).execute([albedo = resolved->albedo_ao, depth, readback, color_layer, depth_layer](RDGPassContext ctx) {
            const auto buffer = ctx.execution->resolve(readback);
            ctx.command->copy_texture_to_buffer(ctx.execution->resolve(albedo), color_layer, buffer, 0);
            ctx.command->copy_texture_to_buffer(ctx.execution->resolve(depth), depth_layer, buffer, color_bytes);
        }).finish();
    RHIBufferRef output;
    REQUIRE(graph.extract_buffer(readback, output));
    REQUIRE(graph.compile());
    RDGExecution execution(graph, 0);
    REQUIRE(cluster.prepare(*frame, execution, 0));
    backend->get_immediate_command()->submit_pending();
    const auto pool = backend->create_command_pool({backend->get_queue({QUEUE_TYPE_GRAPHICS, 0})});
    const auto commands = pool ? backend->create_command_context(pool) : nullptr;
    const auto profiler = backend->create_gpu_profiler();
    const auto fence = backend->create_fence(true);
    REQUIRE((commands && profiler && fence));
    commands->set_gpu_profiler(profiler.get());
    const auto command = std::make_shared<RHICommandList>(CommandListInfo{.context = commands, .bypass = true});
    auto& profile = ProfileSession::instance();
    REQUIRE(profile.begin("Fallback GBuffer Hi-Z functional coverage"));
    command->begin_command();
    command->gpu_timestamp_begin_frame();
    const bool prepared = execution.prepare_pipeline([&](uint32_t) { return command; }, false);
    command->gpu_timestamp_end_frame();
    command->end_command();
    if (prepared) {
        command->execute(fence);
        fence->wait();
        profiler->collect_results();
    }
    profile.end();
    commands->set_gpu_profiler(nullptr);
    REQUIRE(prepared);

    const auto& timings = profiler->get_results();
    const auto draw = std::ranges::find_if(timings, [](const auto& pass) { return pass.name == "GBuffer_Pass"; });
    REQUIRE(draw != timings.end());
    REQUIRE(draw->pipeline_statistics.available);
    CHECK(draw->pipeline_statistics.input_primitives == 4);
    REQUIRE(output);
    const auto* pixels = static_cast<const uint8_t*>(output->map());
    REQUIRE(pixels);
    const auto expected_color = [&](uint32_t x, uint32_t y) -> Pixel {
        if (x >= 22 && x < 26 && y >= 22 && y < 26) return blue;
        if (x >= 8 && x < 40 && y >= 16 && y < 48) return red;
        if (x >= 36 && x < 52 && y >= 28 && y < 44) return green;
        return black;
    };
    const bool rgba_matches = test_utils::image_matches({pixels, color_bytes}, extent.width, expected_color);
    const auto* depths = reinterpret_cast<const float*>(pixels + color_bytes);
    bool depth_matches = true;
    for (uint32_t y = 0; y < extent.height; ++y) {
        for (uint32_t x = 0; x < extent.width; ++x) {
            const auto color = expected_color(x, y);
            const float expected_depth = color == black ? 1.0f : color == green ? 0.625f : 0.375f;
            depth_matches &= depths[y * extent.width + x] == expected_depth;
        }
    }
    output->unmap();
    CHECK(rgba_matches);
    CHECK(depth_matches);
    CHECK_FALSE(backend->check_debug_messages("Fallback GBuffer Hi-Z coverage"));
    test_utils::TestContext::reset();
}

TEST_CASE("Double-sided masked clusters reveal geometry through alpha holes across Hi-Z frames", "[render][gpu_clusters][dx12]") {
    test_utils::TestContext::reset();
    const auto backend = EngineContext::rhi();
    if (!backend->supports_int64_buffer_atomics() || !backend->supports_direct_resource_indexing())
        SKIP("Shader Model 6.6 buffer atomics and directly indexed textures required");
    backend->check_debug_messages();

    const auto albedo = backend->create_texture({.format = FORMAT_R8G8B8A8_UNORM, .extent = {2, 1, 1},
        .type = RESOURCE_TYPE_TEXTURE});
    REQUIRE(albedo);
    const std::array<uint8_t, 8> texels{255, 255, 255, 0, 255, 255, 255, 255};
    REQUIRE(backend->get_immediate_command()->upload_texture(texels, albedo, {TEXTURE_ASPECT_COLOR, 0, 0, 1}));
    auto red = std::make_shared<render::DrawMaterial>();
    red->pass_mask = PASS_MASK_DEFERRED_PASS;
    red->pbr.emplace();
    red->pbr->albedo = Vec4(1, 0, 0, 1);
    auto leaf = std::make_shared<render::DrawMaterial>(*red);
    leaf->cull_mode = CULL_MODE_NONE;
    leaf->pbr->albedo = Vec4(0, 1, 0, 1);
    leaf->pbr->alpha_clip = 0.5f;
    leaf->pbr->use_albedo_map = 1.0f;
    leaf->textures[0] = albedo;

    // Back-facing card with a transparent left half and a solid right half.
    const auto card = Mesh::Create({{-0.5f, -0.5f, 0.75f}, {0.5f, -0.5f, 0.75f},
        {0.5f, 0.5f, 0.75f}, {-0.5f, 0.5f, 0.75f}}, std::vector<Vec3>(4, Vec3(0, 0, 1)), {},
        {{0.25f, 0.5f}, {0.75f, 0.5f}, {0.75f, 0.5f}, {0.25f, 0.5f}}, {0, 2, 1, 0, 3, 2});
    const auto card_geometry = card->prepare_cluster_geometry();
    const auto background = plane(0.8f, 0.55f, 1)->prepare_cluster_geometry();
    REQUIRE((card_geometry && background));
    const auto masked_count = GENERATE(1u, 1024u);
    CAPTURE(masked_count);
    REQUIRE(card_geometry->clusters.size() == 1);
    std::vector<render::DrawBatch> batches;
    batches.reserve(masked_count + 1);
    batches.push_back({.object_id = 1, .material_snapshot = red, .cluster_geometry = background});
    for (uint32_t i = 0; i < masked_count; ++i) {
        batches.push_back({.object_id = i + 2, .material_snapshot = leaf, .cluster_geometry = card_geometry});
    }
    constexpr Extent2D extent{65, 63};
    const auto pool = backend->create_command_pool({backend->get_queue({QUEUE_TYPE_GRAPHICS, 0})});
    REQUIRE(pool);
    std::vector<uint8_t> previous_albedo;
    render::GpuClusterPass pass;
    REQUIRE(pass.init(FORMAT_D32_SFLOAT));
    REQUIRE(pass.can_shade(batches[1]));
    for (uint64_t frame_id = 0; frame_id < 3; ++frame_id) {
        CAPTURE(frame_id);
        // Move the card from behind the background to its front while keeping history valid.
        auto model = Mat4::Identity();
        model.m[3][2] = frame_id == 0 ? 0.0f : -0.5f;
        const auto inverse_model = model.inverse();
        for (auto& batch : std::span(batches).subspan(1)) {
            batch.model_matrix = model;
            batch.inv_model_matrix = inverse_model;
        }
        RDGBuilder graph;
        const auto depth = graph.create_texture("MaskedDepth").extent({extent.width, extent.height, 1})
            .format(FORMAT_D32_SFLOAT).allow_depth_stencil().finish();
        render::GBufferOutputHandles gbuffer;
        const auto frame = pass.build(graph, batches, Mat4::Identity(), depth, extent, gbuffer, {}, frame_id);
        REQUIRE(frame);
        RHIBufferRef masked_readback;
        const bool check_compact_draw = masked_count == 1024 && frame_id == 0;
        if (check_compact_draw) {
            const auto legacy = graph.get_buffer("ClusterHardwareDrawMain");
            const auto indexed = graph.get_buffer("ClusterIndexedMaskedMainArgs");
            REQUIRE(indexed != RDGBufferHandle(UINT32_MAX));
            const auto buffer = graph.create_buffer("ReadMaskedDraws")
                .size(sizeof(IndexedMainArguments) + sizeof(RHIIndirectCommand))
                .memory_usage(MEMORY_USAGE_GPU_TO_CPU).finish();
            graph.create_copy_pass("ReadMaskedDraws")
                .read_buffer(legacy, sizeof(RHIIndirectCommand), sizeof(RHIIndirectCommand))
                .read_buffer(indexed, 0, sizeof(IndexedMainArguments)).write_buffer(buffer)
                .execute([=](RDGPassContext ctx) {
                    const auto dst = ctx.execution->resolve(buffer);
                    ctx.command->copy_buffer(ctx.execution->resolve(indexed), 0, dst, 0, sizeof(IndexedMainArguments));
                    ctx.command->copy_buffer(ctx.execution->resolve(legacy), sizeof(RHIIndirectCommand), dst,
                        sizeof(IndexedMainArguments), sizeof(RHIIndirectCommand));
                }).finish();
            REQUIRE(graph.extract_buffer(buffer, masked_readback));
        }
        constexpr size_t rate_count = ((extent.width + 1) / 2) * ((extent.height + 1) / 2);
        RHIBufferRef rate_readback;
        const auto rates = graph.get_texture("ClusterVrsRates");
        REQUIRE(rates != RDGTextureHandle(UINT32_MAX));
        if (frame_id == 2) {
            const auto buffer = graph.create_buffer("ReadVrsRates").size(rate_count * sizeof(uint32_t))
                .memory_usage(MEMORY_USAGE_GPU_TO_CPU).finish();
            const TextureSubresourceLayers layers{TEXTURE_ASPECT_COLOR, 0, 0, 1};
            graph.create_copy_pass("ReadVrsRates").from(rates, layers).write_buffer(buffer)
                .execute([=](RDGPassContext ctx) {
                    ctx.command->copy_texture_to_buffer(ctx.execution->resolve(rates), layers, ctx.execution->resolve(buffer), 0);
                }).finish();
            REQUIRE(graph.extract_buffer(buffer, rate_readback));
        }
        RHITextureRef output, normals;
        REQUIRE(graph.extract_texture(gbuffer.albedo_ao, output));
        REQUIRE(graph.extract_texture(gbuffer.normal_roughness, normals));
        REQUIRE(graph.compile());
        RDGExecution execution(graph, 0);
        REQUIRE(pass.prepare(*frame, execution, 0));
        backend->get_immediate_command()->submit_pending();
        const auto command = pool->create_command_list(true);
        const auto fence = backend->create_fence(true);
        REQUIRE((command && fence));
        command->begin_command();
        REQUIRE(execution.prepare_pipeline([&](uint32_t) { return command; }, false));
        command->end_command();
        command->execute(fence);
        pass.publish_history(*frame);
        fence->wait();
        if (check_compact_draw) {
            REQUIRE(masked_readback);
            const auto* indexed = static_cast<const IndexedMainArguments*>(masked_readback->map());
            REQUIRE(indexed);
            const auto* legacy = reinterpret_cast<const RHIIndirectCommand*>(indexed + 1);
            CHECK(legacy->instance_count == 0);
            CHECK(indexed->draw_count == 1);
            CHECK(indexed->draw.instance_count == 1);
            CHECK(indexed->draw.index_count == 6 * masked_count);
            masked_readback->unmap();
        }
        REQUIRE((output && normals));
        std::vector<uint8_t> pixels(extent.width * extent.height * 4);
        const auto readback = backend->create_command_context(nullptr);
        REQUIRE(readback->read_texture(output, pixels.data(), pixels.size()));
        const auto pixel = [&](uint32_t x) {
            Pixel rgba;
            std::copy_n(pixels.data() + (31 * extent.width + x) * 4, 4, rgba.data());
            return rgba;
        };
        CHECK(pixel(22) == Pixel{255, 0, 0, 255});
        const Pixel expected = frame_id == 0 ? Pixel{255, 0, 0, 255} : Pixel{0, 255, 0, 255};
        CHECK(pixel(42) == expected);
        if (frame_id == 1) previous_albedo = pixels;
        if (frame_id == 2) CHECK(std::ranges::equal(previous_albedo, pixels));
        if (frame_id != 0) {
            REQUIRE(readback->read_texture(normals, pixels.data(), pixels.size()));
            CHECK(pixel(42)[2] == 0);
        }
        if (frame_id == 2) {
            REQUIRE(rate_readback);
            const auto* values = static_cast<const uint32_t*>(rate_readback->map());
            REQUIRE(values);
            const std::span rate_data(values, rate_count);
            CHECK(std::ranges::find(rate_data, 0u) != rate_data.end());
            CHECK(std::ranges::find(rate_data, 0xe4u) != rate_data.end());
            rate_readback->unmap();
        }
    }
    CHECK_FALSE(backend->check_debug_messages("Double-sided masked clusters"));
    test_utils::TestContext::reset();
}

TEST_CASE("Directional shadow draws cull in light space and preserve masked holes", "[render][gpu_clusters][directional_shadow][dx12]") {
    test_utils::TestContext::reset();
    const auto backend = EngineContext::rhi();
    if (!backend->supports_int64_buffer_atomics() || !backend->supports_direct_resource_indexing())
        SKIP("Shader Model 6.6 buffer atomics and directly indexed textures required");

    const auto albedo = backend->create_texture({.format = FORMAT_R8G8B8A8_UNORM, .extent = {2, 1, 1},
        .type = RESOURCE_TYPE_TEXTURE});
    REQUIRE(albedo);
    const std::array<uint8_t, 8> texels{255, 255, 255, 0, 255, 255, 255, 255};
    REQUIRE(backend->get_immediate_command()->upload_texture(texels, albedo, {TEXTURE_ASPECT_COLOR, 0, 0, 1}));
    const auto opaque = cluster_material({255, 255, 255, 255});
    auto masked = std::make_shared<render::DrawMaterial>(*opaque);
    masked->cull_mode = CULL_MODE_NONE;
    masked->pbr->alpha_clip = 0.5f;
    masked->pbr->use_albedo_map = 1.0f;
    masked->textures[0] = albedo;

    const auto background = plane(0.8f, 0.55f, 1);
    const auto card = Mesh::Create({{-0.5f, -0.5f, 0.25f}, {0.5f, -0.5f, 0.25f},
        {0.5f, 0.5f, 0.25f}, {-0.5f, 0.5f, 0.25f}}, std::vector<Vec3>(4, Vec3(0, 0, 1)), {},
        {{0.25f, 0.5f}, {0.75f, 0.5f}, {0.75f, 0.5f}, {0.25f, 0.5f}}, {0, 2, 1, 0, 3, 2});
    const auto batch = [](const MeshRef& mesh, const std::shared_ptr<render::DrawMaterial>& material) {
        return render::DrawBatch{.vertex_buffer = mesh->get_vertex_buffer()->position_buffer_,
            .texcoord_buffer = mesh->get_vertex_buffer()->tex_coord_buffer_,
            .index_buffer = mesh->get_index_buffer()->buffer_, .index_count = mesh->get_index_count(),
            .bounds = mesh->get_bounding_box(), .material_snapshot = material,
            .cluster_geometry = mesh->prepare_cluster_geometry()};
    };
    auto disabled = std::make_shared<render::DrawMaterial>(*opaque);
    disabled->cast_shadow = false;
    std::array batches{batch(background, opaque), batch(card, masked), batch(background, opaque), batch(background, disabled)};
    batches[0].pvs_visible = false; // A hidden main-view batch still casts into the light frustum.
    batches[2].model_matrix.m[3][0] = 3.0f;
    batches[3].model_matrix.m[3][2] = -0.4f;
    auto camera = Mat4::Identity();
    camera.m[3][0] = -3.0f;

    constexpr Extent2D extent{64, 64};
    RDGBuilder graph;
    const auto depth = [&](const char* name) {
        return graph.create_texture(name).extent({extent.width, extent.height, 1})
            .format(FORMAT_D32_SFLOAT).allow_depth_stencil().finish();
    };
    const auto shadow_depth = depth("DirectionalShadowTestDepth");
    render::GpuClusterPass pass;
    REQUIRE(pass.init(FORMAT_D32_SFLOAT));
    render::GBufferOutputHandles gbuffer;
    const auto frame = pass.build(graph, batches, camera, depth("DirectionalShadowTestCameraDepth"), extent, gbuffer,
        {}, std::nullopt, true);
    REQUIRE(frame);
    REQUIRE(pass.add_directional_shadow(graph, *frame, shadow_depth, extent.width, Mat4::Identity()));
    constexpr uint32_t depth_bytes = extent.width * extent.height * sizeof(float);
    const auto readback = graph.create_buffer("DirectionalShadowReadback").size(depth_bytes)
        .memory_usage(MEMORY_USAGE_GPU_TO_CPU).finish();
    const TextureSubresourceLayers layers{TEXTURE_ASPECT_DEPTH, 0, 0, 1};
    graph.create_copy_pass("CopyDirectionalShadow").from(shadow_depth, layers).write_buffer(readback)
        .execute([=](RDGPassContext ctx) {
            ctx.command->copy_texture_to_buffer(ctx.execution->resolve(shadow_depth), layers, ctx.execution->resolve(readback), 0);
        }).finish();
    const auto arguments = graph.get_buffer("DirectionalShadowDrawArgs");
    REQUIRE(arguments != RDGBufferHandle(UINT32_MAX));
    constexpr uint32_t argument_bytes = 8 * sizeof(RHIIndirectCommand);
    const auto argument_readback = graph.create_buffer("DirectionalShadowArgsReadback").size(argument_bytes)
        .memory_usage(MEMORY_USAGE_GPU_TO_CPU).finish();
    graph.create_copy_pass("CopyDirectionalShadowArgs").read_buffer(arguments).write_buffer(argument_readback)
        .execute([=](RDGPassContext ctx) {
            ctx.command->copy_buffer(ctx.execution->resolve(arguments), 0, ctx.execution->resolve(argument_readback), 0, argument_bytes);
        }).finish();
    RHIBufferRef output, output_arguments;
    REQUIRE(graph.extract_buffer(readback, output));
    REQUIRE(graph.extract_buffer(argument_readback, output_arguments));
    REQUIRE(graph.compile());
    RDGExecution execution(graph, 0);
    REQUIRE(pass.prepare(*frame, execution, 0));
    backend->get_immediate_command()->submit_pending();
    const auto pool = backend->create_command_pool({backend->get_queue({QUEUE_TYPE_GRAPHICS, 0})});
    REQUIRE(pool);
    const auto command = pool->create_command_list(true);
    const auto fence = backend->create_fence(true);
    REQUIRE((command && fence));
    command->begin_command();
    REQUIRE(execution.prepare_pipeline([&](uint32_t) { return command; }, false));
    command->end_command();
    command->execute(fence);
    fence->wait();
    REQUIRE(output);
    const auto* pixels = static_cast<const float*>(output->map());
    REQUIRE(pixels);
    CHECK(pixels[32 * extent.width + 2] == 1.0f);
    CHECK(pixels[32 * extent.width + 20] == Catch::Approx(0.55f));
    CHECK(pixels[32 * extent.width + 44] == Catch::Approx(0.25f));
    output->unmap();
    REQUIRE(output_arguments);
    const auto* draws = static_cast<const RHIIndirectCommand*>(output_arguments->map());
    REQUIRE(draws);
    CHECK(draws[0].instance_count == 1);
    CHECK(draws[4].instance_count == 1);
    output_arguments->unmap();
    CHECK_FALSE(backend->check_debug_messages("Directional shadow clusters"));
    test_utils::TestContext::reset();
}

TEST_CASE("Virtual shadow clipmaps retain overlapping pages and refresh when a caster moves", "[render][gpu_clusters][virtual_shadow][dx12]") {
    test_utils::TestContext::reset();
    const auto backend = EngineContext::rhi();
    if (!backend->supports_int64_buffer_atomics() || !backend->supports_direct_resource_indexing())
        SKIP("Cluster rendering is unavailable");

    const auto mesh = plane(1.6f, 0.55f, 1);
    render::DrawBatch batch{.vertex_buffer = mesh->get_vertex_buffer()->position_buffer_,
        .index_buffer = mesh->get_index_buffer()->buffer_, .index_count = mesh->get_index_count(),
        .bounds = mesh->get_bounding_box(), .material_snapshot = cluster_material({255, 255, 255, 255}),
        .cluster_geometry = mesh->prepare_cluster_geometry()};
    render::GpuClusterPass pass;
    REQUIRE(pass.init(FORMAT_D32_SFLOAT));
    const auto pool = backend->create_command_pool({backend->get_queue({QUEUE_TYPE_GRAPHICS, 0})});
    REQUIRE(pool);

    constexpr Extent2D extent{16, 16};
    constexpr size_t table_width = render::virtual_shadow_pages_per_axis;
    constexpr size_t atlas_size = render::virtual_shadow_size;
    std::vector<float> atlas_pixels(atlas_size * atlas_size * render::virtual_shadow_level_count);
    std::array<float, table_width * table_width * render::virtual_shadow_level_count> table_values{};
    uint32_t original_slot = 0;
    for (uint64_t frame_id = 0; frame_id < 5; ++frame_id) {
        CAPTURE(frame_id);
        batch.model_matrix.m[3][2] = frame_id == 4 ? -0.3f : 0.0f;
        render::VirtualShadowClipmap clipmap;
        auto& near_level = clipmap.front();
        auto& far_level = clipmap.back();
        far_level.view_projection.m[0][0] = 0.5f;
        far_level.view_projection.m[1][1] = 0.5f;
        if (frame_id >= 2) {
            near_level.page_origin = {1, -1};
            near_level.view_projection.m[3][0] = -2.0f / table_width;
            near_level.view_projection.m[3][1] = -2.0f / table_width;
        }
        auto receiver_inverse = Mat4::Identity();
        receiver_inverse.m[0][0] = frame_id == 3 ? 0.5f : 0.2f;
        receiver_inverse.m[1][1] = 0.2f;
        receiver_inverse.m[3][0] = frame_id == 3 ? 0.85f : 0.0f;
        RDGBuilder graph;
        const auto make_depth = [&](const char* name) {
            return graph.create_texture(name).extent({extent.width, extent.height, 1}).format(FORMAT_D32_SFLOAT)
                .allow_depth_stencil().finish();
        };
        const auto receiver_depth = make_depth("VirtualShadowTestReceiverDepth");
        graph.create_render_pass("VirtualShadowTestReceivers")
            .depth_stencil(receiver_depth, ATTACHMENT_LOAD_OP_CLEAR, ATTACHMENT_STORE_OP_STORE, 0.75f).finish();
        render::GBufferOutputHandles gbuffer;
        const auto frame = pass.build(graph, std::span(&batch, 1), Mat4::Identity(), make_depth("VirtualShadowTestSceneDepth"),
            extent, gbuffer, {}, frame_id, true);
        REQUIRE(frame);
        REQUIRE(pass.can_build_virtual_shadow(*frame));
        const auto shadow = pass.add_virtual_shadow(graph, *frame, receiver_depth, receiver_inverse, clipmap);
        const auto near_args = graph.get_buffer("VirtualShadowNearDispatchArgs");
        const auto far_args = graph.get_buffer("VirtualShadowFarDispatchArgs");
        REQUIRE(near_args != RDGBufferHandle(UINT32_MAX));
        REQUIRE(far_args != RDGBufferHandle(UINT32_MAX));
        constexpr uint32_t args_bytes = 6 * sizeof(uint32_t);
        const auto readback = graph.create_buffer("VirtualShadowArgsReadback").size(2 * args_bytes)
            .memory_usage(MEMORY_USAGE_GPU_TO_CPU).finish();
        graph.create_copy_pass("ReadVirtualShadowArgs").read_buffer(near_args).read_buffer(far_args).write_buffer(readback)
            .execute([=](RDGPassContext context) {
                const auto destination = context.execution->resolve(readback);
                context.command->copy_buffer(context.execution->resolve(near_args), 0, destination, 0, args_bytes);
                context.command->copy_buffer(context.execution->resolve(far_args), 0, destination, args_bytes, args_bytes);
            }).finish();
        RHIBufferRef output_args;
        RHITextureRef output_table, output_atlas;
        REQUIRE(graph.extract_buffer(readback, output_args));
        REQUIRE(graph.extract_texture(shadow.page_table, output_table));
        REQUIRE(graph.extract_texture(shadow.atlas, output_atlas));
        REQUIRE(graph.compile());
        RDGExecution execution(graph, 0);
        REQUIRE(pass.prepare(*frame, execution, 0));
        backend->get_immediate_command()->submit_pending();
        const auto command = pool->create_command_list(true);
        const auto fence = backend->create_fence(true);
        REQUIRE((command && fence));
        command->begin_command();
        REQUIRE(execution.prepare_pipeline([&](uint32_t) { return command; }, false));
        command->end_command();
        command->execute(fence);
        pass.publish_history(*frame);
        fence->wait();
        const auto* draw_args = static_cast<const uint32_t*>(output_args->map());
        REQUIRE(draw_args);
        const uint32_t dirty_count = draw_args[5];
        const uint32_t far_dirty_count = draw_args[11];
        output_args->unmap();
        if (frame_id == 1 || frame_id == 2) CHECK(dirty_count == 0);
        else CHECK(dirty_count > 0);
        if (frame_id == 3) CHECK(far_dirty_count > 0);
        else CHECK(far_dirty_count == 0);

        const auto read = backend->create_command_context(nullptr);
        REQUIRE(read->read_texture(output_table, table_values.data(), sizeof(table_values)));
        const auto center_x = int32_t(table_width / 2) - near_level.page_origin[0];
        const auto center_y = int32_t(table_width / 2) - near_level.page_origin[1];
        const auto slot = uint32_t(table_values[center_y * table_width + center_x]);
        REQUIRE(slot > 0);
        if (frame_id == 0) original_slot = slot;
        CHECK(slot == original_slot);
        if (frame_id >= 2) {
            const auto exposed_slot = uint32_t(table_values[center_y * table_width + table_width - 1]);
            CHECK(exposed_slot == (frame_id == 3 ? (table_width / 2) * table_width + 1 : 0));
        }
        if (frame_id != 1) {
            REQUIRE(read->read_texture(output_atlas, atlas_pixels.data(), uint32_t(atlas_pixels.size() * sizeof(float))));
            const auto page_depth = [&](uint32_t physical_slot) {
                const auto location = (physical_slot - 1) % table_width + (physical_slot - 1) / table_width * atlas_size;
                return atlas_pixels[location * render::virtual_shadow_page_size];
            };
            CHECK(page_depth(slot) == Catch::Approx(frame_id == 4 ? 0.25f : 0.55f));
            if (frame_id == 3) {
                const auto far_slot = uint32_t(table_values[(table_width + table_width / 2) * table_width + 12]);
                REQUIRE(far_slot > table_width * table_width);
                CHECK(page_depth(far_slot) == Catch::Approx(0.55f));
            }
        }
    }
    CHECK_FALSE(backend->check_debug_messages("Virtual shadow pages"));
    test_utils::TestContext::reset();
}

TEST_CASE("Batched cluster Hi-Z preserves max depth at every level", "[render][gpu_clusters][dx12]") {
    test_utils::TestContext::reset();
    const auto backend = EngineContext::rhi();
    if (!backend->supports_int64_buffer_atomics() || !backend->supports_direct_resource_indexing())
        SKIP("Shader Model 6.6 buffer atomics and directly indexed textures required");
    backend->check_debug_messages();
    render::GpuClusterPass pass;
    REQUIRE(pass.init(FORMAT_D32_SFLOAT));
    const auto pool = backend->create_command_pool({backend->get_queue({QUEUE_TYPE_GRAPHICS, 0})});
    REQUIRE(pool);
    const std::array batches{render::DrawBatch{.material_snapshot = cluster_material({255, 255, 255, 255}),
        .cluster_geometry = plane(1.2f, 2.0f, 3, 0.2f)->prepare_cluster_geometry()}};
    auto projection = Mat4::Identity();
    projection.m[2][2] = 100.0f / 99.9f;
    projection.m[2][3] = 1.0f;
    projection.m[3][2] = -10.0f / 99.9f;
    projection.m[3][3] = 0.0f;
    for (const auto extent : {Extent2D{1, 1}, Extent2D{3, 65}, Extent2D{129, 127}}) {
        CAPTURE(extent.width, extent.height);
        RDGBuilder graph;
        render::GBufferOutputHandles gbuffer;
        const auto depth = graph.create_texture("HiZTestDepth").extent({extent.width, extent.height, 1})
            .format(FORMAT_D32_SFLOAT).allow_depth_stencil().finish();
        const auto frame = pass.build(graph, batches, projection, depth, extent, gbuffer, {}, 0);
        REQUIRE(frame);
        RHITextureRef output;
        REQUIRE(graph.extract_texture(gbuffer.albedo_ao, output));
        const auto info = render::get_hi_z_texture_info(extent);
        std::vector<uint32_t> offsets{0};
        std::vector<Extent2D> sizes;
        for (uint32_t mip = 0; mip < info.mip_levels; ++mip) {
            const auto size = sizes.emplace_back((std::max)(1u, info.extent.width >> mip), (std::max)(1u, info.extent.height >> mip));
            offsets.push_back(offsets.back() + size.width * size.height);
        }
        const auto visibility = graph.get_buffer("ClusterSharedVisibility");
        const auto visibility_bytes = extent.width * extent.height * 2 * sizeof(uint32_t);
        const std::array pyramids{graph.get_texture("ClusterMainHiZ"), graph.get_texture("ClusterHistoryHiZ")};
        auto packed = backend->create_buffer({.size = visibility_bytes, .memory_usage = MEMORY_USAGE_GPU_TO_CPU});
        auto levels = backend->create_buffer({.size = pyramids.size() * offsets.back() * sizeof(float),
            .memory_usage = MEMORY_USAGE_GPU_TO_CPU});
        REQUIRE((packed && levels));
        const auto packed_dst = graph.create_buffer("PackedDepthReadback").import(packed, RESOURCE_STATE_TRANSFER_DST).finish();
        const auto levels_dst = graph.create_buffer("HiZReadback").import(levels, RESOURCE_STATE_TRANSFER_DST).finish();
        auto copy = graph.create_copy_pass("ReadDepthPyramids").read_buffer(visibility)
            .write_buffer(packed_dst).write_buffer(levels_dst);
        for (const auto pyramid : pyramids) {
            for (uint32_t mip = 0; mip < info.mip_levels; ++mip) copy.from(pyramid, {TEXTURE_ASPECT_COLOR, mip, 0, 1});
        }
        copy.execute([=](RDGPassContext ctx) {
            ctx.command->copy_buffer(ctx.execution->resolve(visibility), 0, ctx.execution->resolve(packed_dst), 0, visibility_bytes);
            for (size_t i = 0; i < pyramids.size(); ++i) {
                for (uint32_t mip = 0; mip < info.mip_levels; ++mip) {
                    ctx.command->copy_texture_to_buffer(ctx.execution->resolve(pyramids[i]), {TEXTURE_ASPECT_COLOR, mip, 0, 1},
                        ctx.execution->resolve(levels_dst), (i * offsets.back() + offsets[mip]) * sizeof(float));
                }
            }
        }).finish();
        REQUIRE(graph.compile());
        RDGExecution execution(graph, 0);
        REQUIRE(pass.prepare(*frame, execution, 0));
        backend->get_immediate_command()->submit_pending();
        const auto command = pool->create_command_list(true);
        const auto fence = backend->create_fence(true);
        REQUIRE((command && fence));
        command->begin_command();
        REQUIRE(execution.prepare_pipeline([&](uint32_t) { return command; }, false));
        command->end_command();
        command->execute(fence);
        fence->wait();
        const auto* pixels = static_cast<const uint32_t*>(packed->map());
        const auto* actual = static_cast<const float*>(levels->map());
        REQUIRE((pixels && actual));
        std::vector<float> source(extent.width * extent.height);
        for (size_t i = 0; i < source.size(); ++i) {
            const auto bits = pixels[2 * i + 1];
            source[i] = bits == UINT32_MAX ? 1.0f : std::bit_cast<float>(bits);
        }
        CHECK(std::ranges::any_of(source, [](float value) { return value < 1.0f; }));
        auto input_size = extent;
        for (uint32_t mip = 0; mip < info.mip_levels; ++mip) {
            CAPTURE(mip);
            const auto output_size = sizes[mip];
            std::vector<float> expected(output_size.width * output_size.height, 1.0f);
            for (uint32_t y = 0; y < output_size.height && 2 * y < input_size.height; ++y) {
                for (uint32_t x = 0; x < output_size.width && 2 * x < input_size.width; ++x) {
                    float& farthest = expected[y * output_size.width + x];
                    farthest = 0;
                    for (uint32_t row = 2 * y; row < (std::min)(2 * y + 2, input_size.height); ++row) {
                        for (uint32_t col = 2 * x; col < (std::min)(2 * x + 2, input_size.width); ++col)
                            farthest = (std::max)(farthest, source[row * input_size.width + col]);
                    }
                }
            }
            for (size_t i = 0; i < pyramids.size(); ++i)
                CHECK(std::ranges::equal(expected, std::span(actual + i * offsets.back() + offsets[mip], expected.size())));
            source = std::move(expected);
            input_size = output_size;
        }
        packed->unmap();
        levels->unmap();
    }
    CHECK_FALSE(backend->check_debug_messages("Batched Cluster Hi-Z"));
    test_utils::TestContext::reset();
}
