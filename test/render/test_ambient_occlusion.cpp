#include "test/test_assertions.h"
#include "test/test_utils.h"
#include "engine/core/utils/path_utils.h"
#include "engine/function/asset/asset_manager.h"
#include "engine/function/framework/component/camera_component.h"
#include "engine/function/framework/component/directional_light_component.h"
#include "engine/function/framework/component/mesh_renderer_component.h"
#include "engine/function/framework/component/transform_component.h"
#include "engine/function/framework/scene.h"
#include "engine/function/render/render_resource/mesh.h"
#include "engine/function/render/render_resource/model.h"
#include "engine/function/render/render_system/render_system.h"
#include "engine/main/engine_context.h"

#include <algorithm>
#include <cmath>

namespace {

bool create_occlusion_scene(const std::string& path) {
    auto scene = std::make_shared<Scene>();
    auto* camera = scene->create_entity("Camera");
    camera->add_component<TransformComponent>();
    camera->add_component<CameraComponent>()->set_fov(60.0f);
    auto* light = scene->create_entity("No direct light")->add_component<DirectionalLightComponent>();
    light->set_intensity(0.0f);

    auto neutral = std::make_shared<PBRMaterial>();
    neutral->set_diffuse({0.8f, 0.8f, 0.8f, 1.0f});
    auto model = std::make_shared<Model>();
    model->add_slot(Mesh::Create({{-3, -1, 1}, {3, -1, 1}, {3, -1, 4.5f}, {-3, -1, 4.5f}},
        std::vector<Vec3>(4, Vec3::UnitY()), {}, {}, {0, 1, 2, 0, 2, 3}), neutral);
    model->add_slot(Mesh::Create({{-3, -1, 4.5f}, {3, -1, 4.5f}, {3, 1.5f, 4.5f}, {-3, 1.5f, 4.5f}},
        std::vector<Vec3>(4, -Vec3::UnitZ()), {}, {}, {0, 1, 2, 0, 2, 3}), neutral);

    auto emitter = std::make_shared<PBRMaterial>();
    emitter->set_diffuse({0, 0, 0, 1});
    emitter->set_emission({0.25f, 0.10f, 0.02f, 1});
    model->add_slot(Mesh::Create({{0.75f, -0.99f, 4.47f}, {1.25f, -0.99f, 4.47f},
        {1.25f, -0.55f, 4.47f}, {0.75f, -0.55f, 4.47f}},
        std::vector<Vec3>(4, -Vec3::UnitZ()), {}, {}, {0, 1, 2, 0, 2, 3}), emitter);
    auto* room = scene->create_entity("Floor and wall");
    room->add_component<TransformComponent>();
    room->add_component<MeshRendererComponent>()->set_model(model);
    EngineContext::asset()->save_asset(scene, path);
    return true;
}

float average_channel(const std::vector<uint8_t>& image, Extent2D extent, float x0, float y0, float x1, float y1) {
    uint64_t sum = 0;
    uint32_t count = 0;
    for (uint32_t y = uint32_t(y0 * extent.height); y < uint32_t(y1 * extent.height); ++y) {
        for (uint32_t x = uint32_t(x0 * extent.width); x < uint32_t(x1 * extent.width); ++x) {
            sum += image[(size_t(y) * extent.width + x) * 4];
            ++count;
        }
    }
    return float(sum) / count;
}

} // namespace

TEST_CASE("Ambient occlusion shades the floor at a contact edge and preserves open light", "[render][pbr][ambient_occlusion]") {
    test_utils::TestContext::reset();
    auto* renderer = EngineContext::render_system();
    const auto output = utils::get_engine_path() / "build/test-results";
    test_utils::RenderTestApp::Config config;
    config.scene_path = "/Game/ambient_occlusion/scene.asset";
    config.create_scene_func = create_occlusion_scene;
    config.max_frames = 3;
    config.capture_frame = 3;
    config.screenshot_path = (output / "ambient-occlusion-disabled.png").string();
    std::vector<uint8_t> baseline;
    REQUIRE(test_utils::RenderTestApp::run(config, baseline));

    renderer->set_ambient_occlusion_strength(1.0f);
    config.create_scene_func = nullptr;
    config.screenshot_path = (output / "ambient-occlusion-enabled.png").string();
    std::vector<uint8_t> occluded;
    REQUIRE(test_utils::RenderTestApp::run(config, occluded));
    const auto extent = renderer->get_swapchain()->get_extent();
    REQUIRE(occluded.size() == size_t(extent.width) * extent.height * 4);
    REQUIRE(baseline.size() == occluded.size());

    // Measure the floor immediately below the projected wall seam.
    const float corner_base = average_channel(baseline, extent, 0.38f, 0.695f, 0.53f, 0.705f);
    const float corner_ao = average_channel(occluded, extent, 0.38f, 0.695f, 0.53f, 0.705f);
    const float open_base = average_channel(baseline, extent, 0.38f, 0.83f, 0.53f, 0.88f);
    const float open_ao = average_channel(occluded, extent, 0.38f, 0.83f, 0.53f, 0.88f);
    const float emission_base = average_channel(baseline, extent, 0.604f, 0.637f, 0.629f, 0.682f);
    const float emission_ao = average_channel(occluded, extent, 0.604f, 0.637f, 0.629f, 0.682f);
    CAPTURE(corner_base, corner_ao, open_base, open_ao, emission_base, emission_ao);
    CHECK(corner_base > corner_ao + 4.0f);
    CHECK(open_base > 25.0f);
    CHECK(std::abs(open_base - open_ao) < 0.5f);
    CHECK(emission_base > 100.0f);
    CHECK(emission_ao == emission_base);
    test_utils::TestContext::reset();
}

TEST_CASE("RDG runs a later AO dispatch alongside independent graphics and joins before the consumer",
    "[render][rdg][rdg_compile][ambient_occlusion][dx12]") {
    test_utils::TestContext::reset();
    {
        const auto backend = EngineContext::rhi();
        const auto graphics = backend->get_queue({QUEUE_TYPE_GRAPHICS, 0});
        const auto compute = backend->get_queue({QUEUE_TYPE_COMPUTE, 0});
        if (!compute) SKIP("This adapter has no compute queue");
        if (!backend->supports_typed_texture_store(FORMAT_R8_UNORM)) SKIP("This adapter cannot store R8_UNORM UAVs");
        const auto graphics_pool = backend->create_command_pool({graphics});
        const auto compute_pool = backend->create_command_pool({compute});
        REQUIRE(graphics_pool);
        REQUIRE(compute_pool);

        RDGBuilder graph;
        const auto independent = graph.create_texture("IndependentColor").extent({13, 7, 1})
            .format(FORMAT_R8G8B8A8_UNORM).allow_render_target().finish();
        const auto independent_pass = graph.create_render_pass("IndependentColor")
            .color(0, independent, ATTACHMENT_LOAD_OP_CLEAR, ATTACHMENT_STORE_OP_STORE, {0, 1, 0, 1}).finish();
        RHITextureRef independent_output;
        graph.extract_texture(independent, independent_output);

        const auto depth = graph.create_texture("Depth").extent({17, 11, 1})
            .format(FORMAT_D32_SFLOAT).allow_depth_stencil().finish();
        graph.create_render_pass("DepthProducer")
            .depth_stencil(depth, ATTACHMENT_LOAD_OP_CLEAR, ATTACHMENT_STORE_OP_STORE, 1.0f).finish();
        render::AmbientOcclusionPass ambient_occlusion;
        ambient_occlusion.init();
        REQUIRE(ambient_occlusion.is_ready());
        RenderCamera camera{};
        camera.projection = Mat4::Identity();
        const auto visibility = ambient_occlusion.build(graph, depth, camera, 1.0f, render::AmbientOcclusionMode::AsyncCompute);
        const auto destination = graph.create_texture("AOConsumer").extent({9, 6, 1}).format(FORMAT_R8_UNORM).finish();
        graph.create_copy_pass("CopyAO").from(visibility).to(destination).depends_on(independent_pass);
        RHITextureRef copied_output;
        graph.extract_texture(destination, copied_output);
        REQUIRE(graph.compile());

        RDGExecution execution(graph, 0);
        std::vector<RDGQueueCommands> steps;
        REQUIRE(execution.record_async_pipeline(steps));
        REQUIRE(std::ranges::any_of(steps, [](const auto& step) { return step.compute && step.parallel_graphics; }));
        std::vector<RHIAsyncComputeSubmission> submissions;
        const auto record = [&](const RHICommandListRef& list, RHICommandContextRef& context, bool async) {
            if (!list) return;
            context = backend->create_command_context(async ? compute_pool : graphics_pool);
            REQUIRE(context);
            context->set_explicit_barriers(true);
            context->begin_command();
            list->replay(context);
            context->end_command();
        };
        for (const auto& step : steps) {
            auto& submission = submissions.emplace_back();
            record(step.graphics, submission.graphics, false);
            record(step.compute, submission.compute, true);
            record(step.parallel_graphics, submission.parallel_graphics, false);
        }
        const auto fence = backend->create_fence(false);
        REQUIRE(fence);
        REQUIRE(graphics->submit_async(submissions, fence));
        fence->wait();

        const auto readback = backend->create_command_context(nullptr);
        REQUIRE(readback);
        std::vector<uint8_t> visibility_pixels(9 * 6);
        REQUIRE(readback->read_texture(copied_output, visibility_pixels.data(), uint32_t(visibility_pixels.size())));
        CHECK(std::ranges::all_of(visibility_pixels, [](uint8_t value) { return value == 255; }));
        std::vector<uint8_t> independent_pixels(13 * 7 * 4);
        REQUIRE(readback->read_texture(independent_output, independent_pixels.data(), uint32_t(independent_pixels.size())));
        CHECK(test_utils::image_matches(independent_pixels, 13, [](uint32_t, uint32_t) {
            return std::array<uint8_t, 4>{0, 255, 0, 255};
        }));
        CHECK_FALSE(backend->check_debug_messages("RDG async ambient occlusion"));
    }
    test_utils::TestContext::reset();
}
