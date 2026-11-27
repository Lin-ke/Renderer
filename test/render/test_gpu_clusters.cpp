#include "test/test_assertions.h"
#include "test/test_utils.h"
#include "engine/core/utils/path_utils.h"
#include "engine/function/asset/asset_manager.h"
#include "engine/function/render/render_pass/draw_material.h"
#include "engine/function/render/render_pass/gpu_cluster_pass.h"
#include "engine/function/render/render_pass/hi_z_pyramid.h"
#include "engine/function/render/render_resource/mesh.h"
#include "engine/function/render/render_system/render_system.h"
#include "engine/main/engine_context.h"
#include <algorithm>
#include <bit>
#include <catch2/generators/catch_generators.hpp>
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
    const bool cpu_instance_frustum = GENERATE(false, true);
    CAPTURE(cpu_instance_frustum);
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
    outside_model.m[3][0] = 3.0f;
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
        const auto frame = pass.build(graph, batches, view * projection, color, depth, extent,
            {.cpu_instance_frustum = cpu_instance_frustum}, frame_id);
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
    CHECK(pixel(0, 112, 63) == Pixel{0, 0, 0, 255});
    CHECK(pixel(1, 112, 63) == cluster_color(0));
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
    const bool binned = GENERATE(false, true);
    CAPTURE(binned);
    test_utils::TestContext::reset();
    auto backend = EngineContext::rhi();
    if (!backend->supports_int64_buffer_atomics()) SKIP("Shader Model 6.6 buffer int64 atomics required");
    backend->check_debug_messages();
    auto far_left = Mat4::Identity();
    far_left.m[3][0] = -3.25f;
    auto near_right = Mat4::Identity();
    near_right.m[3][0] = 1.32f;
    const std::array batches{
        render::DrawBatch{.model_matrix = far_left, .cluster_geometry = plane(1.55f, 5.0f, 7)->prepare_cluster_geometry()},
        render::DrawBatch{.cluster_geometry = plane(0.8f, 2.0f, 5)->prepare_cluster_geometry()},
        render::DrawBatch{.model_matrix = near_right, .cluster_geometry = plane(0.31f, 2.0f, 6)->prepare_cluster_geometry()},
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
        {.software_edge_limit = 1, .hardware_triangle_bins = binned}, 0);
    REQUIRE(frame);
    RHITextureRef output;
    REQUIRE(graph.extract_texture(color, output));
    const auto ranges = graph.get_buffer("ClusterHardwareRangesMain");
    auto arguments = graph.get_buffer("ClusterHardwareDrawMain");
    auto* argument_node = dynamic_cast<RDGBufferNode*>(graph.get_graph()->GetNode(arguments.id()));
    REQUIRE(argument_node);
    const auto argument_bytes = argument_node->get_info().size;
    constexpr std::array<uint32_t, 6> expected{1, 50, 2, 72, 0, 98};
    auto readback = backend->create_buffer({
        .size = sizeof(expected) + argument_bytes, .memory_usage = MEMORY_USAGE_GPU_TO_CPU});
    REQUIRE(readback);
    const auto dst = graph.create_buffer("OrderReadback").import(readback, RESOURCE_STATE_TRANSFER_DST).finish();
    graph.create_copy_pass("ReadSortedRanges").read_buffer(ranges).read_buffer(arguments).write_buffer(dst)
        .execute([ranges, arguments, dst, argument_bytes](RDGPassContext ctx) {
            const auto buffer = ctx.builder->resolve(dst);
            ctx.command->copy_buffer(ctx.builder->resolve(ranges), 0, buffer, 0, sizeof(expected));
            ctx.command->copy_buffer(ctx.builder->resolve(arguments), 0, buffer, sizeof(expected), argument_bytes);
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
    if (binned) {
        REQUIRE(argument_bytes >= 4 * sizeof(RHIIndirectCommand) + sizeof(uint32_t));
        CHECK(result[(sizeof(expected) + argument_bytes) / sizeof(uint32_t) - 1] == 3);
        constexpr std::array capacities{64u, 96u, 124u};
        for (uint32_t i = 0; i < capacities.size(); ++i) {
            CHECK(draw[i].vertex_count == capacities[i] * 3);
            CHECK(draw[i].instance_count == 1);
            CHECK(draw[i].first_vertex == 0);
            CHECK(draw[i].first_instance == i);
        }
    } else {
        CHECK(draw->vertex_count == render::CLUSTER_MAX_TRIANGLES * 3);
        CHECK(draw->instance_count == batches.size());
        CHECK(draw->first_vertex == 0);
        CHECK(draw->first_instance == 0);
    }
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

TEST_CASE("Cluster visibility resolves hardware and software materials into the same GBuffer", "[render][gpu_clusters][dx12]") {
    test_utils::TestContext::reset();
    const auto backend = EngineContext::rhi();
    if (!backend->supports_int64_buffer_atomics() || !backend->supports_direct_resource_indexing())
        SKIP("Shader Model 6.6 buffer atomics and directly indexed textures required");
    backend->check_debug_messages();
    render::GpuClusterPass pass;
    REQUIRE(pass.init(FORMAT_R8G8B8A8_UNORM, FORMAT_D32_SFLOAT));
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
    const auto frame = pass.build(graph, batches, projection, RDGTextureHandle{UINT32_MAX}, depth, extent, {}, 0, &gbuffer);
    REQUIRE(frame);
    RHITextureRef output;
    REQUIRE(graph.extract_texture(gbuffer.albedo_ao, output));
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
    std::array batches{
        render::DrawBatch{.object_id = 1, .material_snapshot = red, .cluster_geometry = background},
        render::DrawBatch{.object_id = 2, .material_snapshot = leaf, .cluster_geometry = card_geometry},
    };
    constexpr Extent2D extent{65, 63};
    const auto pool = backend->create_command_pool({backend->get_queue({QUEUE_TYPE_GRAPHICS, 0})});
    REQUIRE(pool);
    const std::array modes{
        render::GpuClusterRasterOptions{},
        render::GpuClusterRasterOptions{.packed_material_vertices = true},
        render::GpuClusterRasterOptions{.software_vrs = true},
        render::GpuClusterRasterOptions{.packed_material_vertices = true, .software_vrs = true},
        render::GpuClusterRasterOptions{.packed_material_vertices = true, .software_vrs = true, .hardware_triangle_bins = true},
    };
    std::array<std::vector<uint8_t>, 3> reference_albedo;
    for (const auto& options : modes) {
        render::GpuClusterPass pass;
        REQUIRE(pass.init(FORMAT_R8G8B8A8_UNORM, FORMAT_D32_SFLOAT));
        REQUIRE(pass.can_shade(batches[1]));
        for (uint64_t frame_id = 0; frame_id < 3; ++frame_id) {
            CAPTURE(frame_id, options.packed_material_vertices, options.software_vrs);
            // Move the card from behind the background to its front while keeping history valid.
            batches[1].model_matrix.m[3][2] = frame_id == 0 ? 0.0f : -0.5f;
            batches[1].inv_model_matrix = batches[1].model_matrix.inverse();
            RDGBuilder graph;
            const auto depth = graph.create_texture("MaskedDepth").extent({extent.width, extent.height, 1})
                .format(FORMAT_D32_SFLOAT).allow_depth_stencil().finish();
            render::GBufferOutputHandles gbuffer;
            const auto frame = pass.build(graph, batches, Mat4::Identity(), RDGTextureHandle{UINT32_MAX}, depth, extent,
                options, frame_id, &gbuffer);
            REQUIRE(frame);
            if (options.packed_material_vertices) {
                REQUIRE(graph.get_buffer("ClusterPackedMaterialVertices") != RDGBufferHandle(UINT32_MAX));
            }
            constexpr size_t rate_count = ((extent.width + 1) / 2) * ((extent.height + 1) / 2);
            RHIBufferRef rate_readback;
            if (options.software_vrs) {
                const auto rates = graph.get_texture("ClusterVrsRates");
                REQUIRE(rates != RDGTextureHandle(UINT32_MAX));
                if (frame_id == 2) {
                    const auto buffer = graph.create_buffer("ReadVrsRates").size(rate_count * sizeof(uint32_t))
                        .memory_usage(MEMORY_USAGE_GPU_TO_CPU).finish();
                    const TextureSubresourceLayers layers{TEXTURE_ASPECT_COLOR, 0, 0, 1};
                    graph.create_copy_pass("ReadVrsRates").from(rates, layers).write_buffer(buffer)
                        .execute([=](RDGPassContext ctx) {
                            ctx.command->copy_texture_to_buffer(ctx.builder->resolve(rates), layers, ctx.builder->resolve(buffer), 0);
                        }).finish();
                    REQUIRE(graph.extract_buffer(buffer, rate_readback));
                }
            }
            RHITextureRef output, normals;
            REQUIRE(graph.extract_texture(gbuffer.albedo_ao, output));
            REQUIRE(graph.extract_texture(gbuffer.normal_roughness, normals));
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
            if (reference_albedo[frame_id].empty()) reference_albedo[frame_id] = pixels;
            else CHECK(std::ranges::equal(reference_albedo[frame_id], pixels));
            if (frame_id != 0) {
                REQUIRE(readback->read_texture(normals, pixels.data(), pixels.size()));
                CHECK(pixel(42)[2] == 0);
            }
            if (options.software_vrs && frame_id == 2) {
                REQUIRE(rate_readback);
                const auto* values = static_cast<const uint32_t*>(rate_readback->map());
                REQUIRE(values);
                const std::span rate_data(values, rate_count);
                CHECK(std::ranges::find(rate_data, 0u) != rate_data.end());
                CHECK(std::ranges::find(rate_data, 0xe4u) != rate_data.end());
                rate_readback->unmap();
            }
        }
    }
    CHECK_FALSE(backend->check_debug_messages("Double-sided masked clusters"));
    test_utils::TestContext::reset();
}

TEST_CASE("Batched cluster Hi-Z preserves max depth at every level", "[render][gpu_clusters][dx12]") {
    test_utils::TestContext::reset();
    const auto backend = EngineContext::rhi();
    if (!backend->supports_int64_buffer_atomics()) SKIP("Shader Model 6.6 buffer int64 atomics required");
    backend->check_debug_messages();
    render::GpuClusterPass pass;
    REQUIRE(pass.init(FORMAT_R8G8B8A8_UNORM, FORMAT_D32_SFLOAT));
    const auto pool = backend->create_command_pool({backend->get_queue({QUEUE_TYPE_GRAPHICS, 0})});
    REQUIRE(pool);
    const std::array batches{render::DrawBatch{.cluster_geometry = plane(1.2f, 2.0f, 3, 0.2f)->prepare_cluster_geometry()}};
    auto projection = Mat4::Identity();
    projection.m[2][2] = 100.0f / 99.9f;
    projection.m[2][3] = 1.0f;
    projection.m[3][2] = -10.0f / 99.9f;
    projection.m[3][3] = 0.0f;
    for (const auto extent : {Extent2D{1, 1}, Extent2D{3, 65}, Extent2D{129, 127}}) {
        CAPTURE(extent.width, extent.height);
        RDGBuilder graph;
        const auto color = graph.create_texture("HiZTestColor").extent({extent.width, extent.height, 1})
            .format(FORMAT_R8G8B8A8_UNORM).allow_render_target().finish();
        const auto depth = graph.create_texture("HiZTestDepth").extent({extent.width, extent.height, 1})
            .format(FORMAT_D32_SFLOAT).allow_depth_stencil().finish();
        const auto frame = pass.build(graph, batches, projection, color, depth, extent, {}, 0);
        REQUIRE(frame);
        RHITextureRef output;
        REQUIRE(graph.extract_texture(color, output));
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
            ctx.command->copy_buffer(ctx.builder->resolve(visibility), 0, ctx.builder->resolve(packed_dst), 0, visibility_bytes);
            for (size_t i = 0; i < pyramids.size(); ++i) {
                for (uint32_t mip = 0; mip < info.mip_levels; ++mip) {
                    ctx.command->copy_texture_to_buffer(ctx.builder->resolve(pyramids[i]), {TEXTURE_ASPECT_COLOR, mip, 0, 1},
                        ctx.builder->resolve(levels_dst), (i * offsets.back() + offsets[mip]) * sizeof(float));
                }
            }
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
