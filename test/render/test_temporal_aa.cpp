#include "test/test_assertions.h"
#include <catch2/catch_approx.hpp>
#include "test/frame_sequence.h"
#include "test/test_utils.h"
#include "samples/bistro/scene.h"
#include "engine/core/utils/path_utils.h"
#include "engine/function/asset/asset_manager.h"
#include "engine/function/framework/component/camera_component.h"
#include "engine/function/framework/component/mesh_renderer_component.h"
#include "engine/function/framework/component/transform_component.h"
#include "engine/function/framework/scene.h"
#include "engine/function/render/render_pass/hdr_display_pass.h"
#include "engine/function/render/render_pass/temporal_aa_pass.h"
#include "engine/function/render/render_resource/material.h"
#include "engine/function/render/render_resource/mesh.h"
#include "engine/function/render/render_resource/model.h"
#include "engine/function/render/render_system/render_system.h"
#include "engine/main/engine_context.h"

#include <DirectXPackedVector.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <numbers>
#include <vector>

namespace {

float read_half_channel(const std::vector<uint16_t>& rgba16, size_t pixel, size_t channel) {
    return DirectX::PackedVector::XMConvertHalfToFloat(rgba16[pixel * 4 + channel]);
}

} // namespace

TEST_CASE("Temporal AA accumulates history, clips disocclusions, respects glass reactivity, and sharpens display", "[render][temporal_aa]") {
    test_utils::TestContext::reset();
    const auto backend = EngineContext::rhi();
    render::TemporalAAPass pass;
    REQUIRE(pass.init());
    render::HDRDisplayPass display;
    display.init(FORMAT_R8G8B8A8_UNORM);

    const Extent2D extent{32, 32};
    const Extent3D size{extent.width, extent.height, 1};
    const size_t area = size_t(extent.width) * extent.height;
    const size_t center_pixel = size_t(extent.height / 2) * extent.width + extent.width / 2;

    const Mat4 projection(DirectX::XMMatrixPerspectiveFovLH(std::numbers::pi_v<float> / 2, 1.0f, 0.1f, 50.0f));
    const Vec3 position{0.0f, 0.0f, 0.0f};
    const Mat4 view = Mat4::Identity();
    const Mat4 vp = view * projection;
    const auto device_depth = [&](float z) {
        const auto clip = projection * Vec4(0.0f, 0.0f, z, 1.0f);
        return clip.z / clip.w;
    };

    const auto pool = backend->create_command_pool({backend->get_queue({QUEUE_TYPE_GRAPHICS, 0})});
    REQUIRE(pool);
    const auto readback = backend->create_command_context(nullptr);
    REQUIRE(readback);

    const auto run_taa_frame = [&](Color4 color_value, float opaque_z, std::optional<float> glass_z,
                                   uint64_t frame_id, bool reset, std::vector<uint16_t>& out_rgba16) {
        RDGBuilder graph;
        const auto color = graph.create_texture("TAATestColor").extent(size)
            .format(FORMAT_R16G16B16A16_SFLOAT).allow_render_target().finish();
        const auto depth = graph.create_texture("TAATestDepth").extent(size)
            .format(FORMAT_D32_SFLOAT).allow_depth_stencil().finish();
        graph.create_render_pass("ClearScene")
            .color(0, color, ATTACHMENT_LOAD_OP_CLEAR, ATTACHMENT_STORE_OP_STORE, color_value)
            .depth_stencil(depth, ATTACHMENT_LOAD_OP_CLEAR, ATTACHMENT_STORE_OP_STORE, device_depth(opaque_z), 0)
            .finish();

        std::optional<RDGTextureHandle> glass;
        if (glass_z) {
            glass = graph.create_texture("TAATestGlassDepth").extent(size).format(FORMAT_D32_SFLOAT)
                .array_layers(2).allow_depth_stencil().finish();
            graph.create_render_pass("ClearGlass")
                .depth_stencil(*glass, ATTACHMENT_LOAD_OP_CLEAR, ATTACHMENT_STORE_OP_STORE, device_depth(*glass_z), 0,
                    {TEXTURE_ASPECT_DEPTH, 0, 1, 0, 1})
                .finish();
        }

        const auto frame = pass.build(graph, color, depth, glass, extent, vp.inverse(), vp,
            position, Vec2::Zero(), reset, frame_id);
        REQUIRE(frame);
        RHITextureRef resolved_tex;
        REQUIRE(graph.extract_texture(frame->output, resolved_tex));
        REQUIRE(graph.compile());

        RDGExecution execution(graph, 0);
        REQUIRE(pass.prepare(*frame, execution));
        const auto command = pool->create_command_list(true);
        REQUIRE(command);
        command->begin_command();
        REQUIRE(execution.prepare_pipeline([&](uint32_t) { return command; }, false));
        command->end_command();
        command->execute();
        pass.publish_history(*frame);
        REQUIRE(resolved_tex);

        out_rgba16.resize(area * 4);
        REQUIRE(readback->read_texture(resolved_tex, out_rgba16.data(), uint32_t(out_rgba16.size() * sizeof(uint16_t))));
    };

    // Frame 0 (reset): exact current color.
    std::vector<uint16_t> frame0;
    run_taa_frame({0.8f, 0.2f, 0.1f, 1.0f}, 4.0f, std::nullopt, 0, true, frame0);
    CHECK(read_half_channel(frame0, center_pixel, 0) == Catch::Approx(0.8f).margin(0.01f));

    // Frame 1 (flat color jump on opaque): variance clipping clamps stale history to current neighborhood.
    std::vector<uint16_t> frame1;
    run_taa_frame({0.2f, 0.6f, 0.3f, 1.0f}, 4.0f, std::nullopt, 1, false, frame1);
    CHECK(read_half_channel(frame1, center_pixel, 0) == Catch::Approx(0.2f).margin(0.02f));
    CHECK(read_half_channel(frame1, center_pixel, 1) == Catch::Approx(0.6f).margin(0.02f));

    // Verify opaque temporal blending vs glass reactive blending on a checkered 2-value neighborhood
    // where history lies strictly inside the 3x3 neighborhood AABB.
    const auto make_stripe_texture = [&](float left_red, float right_red) {
        std::vector<uint16_t> data(area * 4);
        for (uint32_t y = 0; y < extent.height; ++y) {
            for (uint32_t x = 0; x < extent.width; ++x) {
                const float r = (x < extent.width / 2) ? left_red : right_red;
                const size_t idx = (size_t(y) * extent.width + x) * 4;
                data[idx + 0] = DirectX::PackedVector::XMConvertFloatToHalf(r);
                data[idx + 1] = DirectX::PackedVector::XMConvertFloatToHalf(0.1f);
                data[idx + 2] = DirectX::PackedVector::XMConvertFloatToHalf(0.1f);
                data[idx + 3] = DirectX::PackedVector::XMConvertFloatToHalf(1.0f);
            }
        }
        auto tex = backend->create_texture({.format = FORMAT_R16G16B16A16_SFLOAT, .extent = size,
            .memory_usage = MEMORY_USAGE_GPU_ONLY, .type = RESOURCE_TYPE_TEXTURE});
        REQUIRE(tex);
        auto immediate = backend->get_immediate_command();
        REQUIRE(immediate);
        REQUIRE(immediate->upload_texture({reinterpret_cast<const uint8_t*>(data.data()), data.size() * sizeof(uint16_t)},
            tex, {TEXTURE_ASPECT_COLOR, 0, 0, 1}));
        immediate->texture_barrier({tex, RESOURCE_STATE_TRANSFER_DST, RESOURCE_STATE_COMMON});
        immediate->flush();
        return tex;
    };

    const auto run_textured_taa = [&](const RHITextureRef& color_tex, std::optional<float> glass_z,
                                      const Mat4& prev_vp, uint64_t frame_id, bool reset, std::vector<uint16_t>& out_rgba16) {
        RDGBuilder graph;
        const auto color = graph.create_texture("ImportedColor").import(color_tex, RESOURCE_STATE_COMMON).finish();
        REQUIRE(graph.set_texture_final_state(color, RESOURCE_STATE_COMMON));
        const auto depth = graph.create_texture("Depth").extent(size).format(FORMAT_D32_SFLOAT).allow_depth_stencil().finish();
        graph.create_render_pass("ClearDepth")
            .depth_stencil(depth, ATTACHMENT_LOAD_OP_CLEAR, ATTACHMENT_STORE_OP_STORE, device_depth(4.0f), 0)
            .finish();
        std::optional<RDGTextureHandle> glass;
        if (glass_z) {
            glass = graph.create_texture("GlassDepth").extent(size).format(FORMAT_D32_SFLOAT)
                .array_layers(2).allow_depth_stencil().finish();
            graph.create_render_pass("ClearGlass")
                .depth_stencil(*glass, ATTACHMENT_LOAD_OP_CLEAR, ATTACHMENT_STORE_OP_STORE, device_depth(*glass_z), 0,
                    {TEXTURE_ASPECT_DEPTH, 0, 1, 0, 1})
                .finish();
        }
        const auto frame = pass.build(graph, color, depth, glass, extent, vp.inverse(), prev_vp,
            position, Vec2::Zero(), reset, frame_id);
        REQUIRE(frame);
        RHITextureRef resolved_tex;
        REQUIRE(graph.extract_texture(frame->output, resolved_tex));
        REQUIRE(graph.compile());
        RDGExecution execution(graph, 0);
        REQUIRE(pass.prepare(*frame, execution));
        const auto command = pool->create_command_list(true);
        command->begin_command();
        REQUIRE(execution.prepare_pipeline([&](uint32_t) { return command; }, false));
        command->end_command();
        command->execute();
        pass.publish_history(*frame);
        out_rgba16.resize(area * 4);
        REQUIRE(readback->read_texture(resolved_tex, out_rgba16.data(), uint32_t(out_rgba16.size() * sizeof(uint16_t))));
    };

    const auto edge_pixel = size_t(extent.height / 2) * extent.width + (extent.width / 2);
    const auto stripe_a = make_stripe_texture(0.1f, 0.9f); // edge_pixel is 0.9
    const auto stripe_b = make_stripe_texture(0.9f, 0.1f); // edge_pixel flips to 0.1 while 0.9 remains in 3x3 AABB

    // Static opaque path: history (0.9) is inside 3x3 AABB [0.1, 0.9], so low blend keeps result near history.
    std::vector<uint16_t> opaque_seed, opaque_blend;
    run_textured_taa(stripe_a, std::nullopt, vp, 10, true, opaque_seed);
    run_textured_taa(stripe_b, std::nullopt, vp, 11, false, opaque_blend);
    const float opaque_red = read_half_channel(opaque_blend, edge_pixel, 0);
    CHECK(opaque_red > 0.55f);
    CHECK(opaque_red < 0.89f);

    // Static glass path: with zero motion, glass stays temporally stabilized (no specular strobing).
    std::vector<uint16_t> static_glass_seed, static_glass_blend;
    run_textured_taa(stripe_a, 2.0f, vp, 20, true, static_glass_seed);
    run_textured_taa(stripe_b, 2.0f, vp, 21, false, static_glass_blend);
    const float static_glass_red = read_half_channel(static_glass_blend, edge_pixel, 0);
    CHECK(static_glass_red == Catch::Approx(opaque_red).margin(0.02f));

    // Moving glass path: under camera motion, glass_z (2.0) < opaque_z (4.0) activates reactive mask.
    Mat4 moved_prev_view = Mat4::Identity();
    moved_prev_view(3, 0) = 0.5f; // Reprojects right into stripe_a's 0.9 half (+2..4 px motion).
    const Mat4 moved_prev_vp = moved_prev_view * projection;
    std::vector<uint16_t> moving_opaque_seed, moving_opaque_blend;
    run_textured_taa(stripe_a, std::nullopt, vp, 30, true, moving_opaque_seed);
    run_textured_taa(stripe_b, std::nullopt, moved_prev_vp, 31, false, moving_opaque_blend);
    const float moving_opaque_red = read_half_channel(moving_opaque_blend, edge_pixel, 0);

    std::vector<uint16_t> moving_glass_seed, moving_glass_blend;
    run_textured_taa(stripe_a, 2.0f, vp, 40, true, moving_glass_seed);
    run_textured_taa(stripe_b, 2.0f, moved_prev_vp, 41, false, moving_glass_blend);
    const float moving_glass_red = read_half_channel(moving_glass_blend, edge_pixel, 0);
    CHECK(moving_glass_red < moving_opaque_red - 0.15f);

    // Verify HDRDisplay CAS sharpening leaves flat interiors intact and increases local edge contrast.
    const auto mid_stripe = make_stripe_texture(0.25f, 0.55f);
    const auto run_display = [&](float sharpen, std::vector<uint8_t>& out_rgba8) {
        RDGBuilder graph;
        const auto src = graph.create_texture("HDRSource").import(mid_stripe, RESOURCE_STATE_COMMON).finish();
        REQUIRE(graph.set_texture_final_state(src, RESOURCE_STATE_COMMON));
        const auto dst = graph.create_texture("LDRTarget").extent(size)
            .format(FORMAT_R8G8B8A8_UNORM).allow_render_target().finish();
        REQUIRE(display.build(graph, src, dst, extent, 0.0f, false, sharpen));
        RHITextureRef target_tex;
        REQUIRE(graph.extract_texture(dst, target_tex));
        REQUIRE(graph.compile());
        RDGExecution execution(graph, 0);
        const auto command = pool->create_command_list(true);
        command->begin_command();
        REQUIRE(execution.prepare_pipeline([&](uint32_t) { return command; }, false));
        command->end_command();
        command->execute();
        out_rgba8.resize(area * 4);
        REQUIRE(readback->read_texture(target_tex, out_rgba8.data(), uint32_t(out_rgba8.size())));
    };

    std::vector<uint8_t> unsharpened, sharpened;
    run_display(0.0f, unsharpened);
    run_display(0.5f, sharpened);
    const size_t flat_left = (size_t(extent.height / 2) * extent.width + 4) * 4;
    const size_t flat_right = (size_t(extent.height / 2) * extent.width + (extent.width - 4)) * 4;
    const size_t edge_left = (size_t(extent.height / 2) * extent.width + (extent.width / 2 - 1)) * 4;
    const size_t edge_right = (size_t(extent.height / 2) * extent.width + (extent.width / 2)) * 4;
    CHECK(std::abs(int(sharpened[flat_left]) - int(unsharpened[flat_left])) <= 1);
    CHECK(std::abs(int(sharpened[flat_right]) - int(unsharpened[flat_right])) <= 1);
    const int contrast_unsharpened = int(unsharpened[edge_right]) - int(unsharpened[edge_left]);
    const int contrast_sharpened = int(sharpened[edge_right]) - int(sharpened[edge_left]);
    CHECK(contrast_sharpened > contrast_unsharpened);
    CHECK_FALSE(backend->check_debug_messages("Temporal AA and display sharpening"));
    test_utils::TestContext::reset();
}

TEST_CASE("Temporal AA preserves subpixel coverage at a sloped scene edge", "[render][temporal_aa]") {
    test_utils::TestContext::reset();
    auto* renderer = EngineContext::render_system();
    REQUIRE(renderer->temporal_aa_ready());
    renderer->set_display_exposure(0.0f);

    const auto output = utils::get_engine_path() / "build/test-results";
    test_utils::RenderTestApp::Config config;
    config.scene_path = "/Game/temporal_aa/scene.asset";
    config.max_frames = 2;
    config.capture_frame = 2;
    config.screenshot_path = (output / "taa-disabled.png").string();
    config.create_scene_func = [](const std::string& path) {
        auto scene = std::make_shared<Scene>();
        auto* camera = scene->create_entity("Camera");
        camera->add_component<TransformComponent>();
        camera->add_component<CameraComponent>()->set_fov(60.0f);

        auto material = std::make_shared<PBRMaterial>();
        material->set_cull_mode(CULL_MODE_NONE);
        material->set_diffuse({0.0f, 0.0f, 0.0f, 1.0f});
        material->set_emission({1.0f, 0.0f, 0.0f, 1.0f});
        auto triangle = Mesh::Create({{-1.0f, -0.7f, 3.0f}, {1.0f, -0.7f, 3.0f}, {0.83f, 0.85f, 3.0f}},
            std::vector<Vec3>(3, -Vec3::UnitZ()), {}, {}, {0, 1, 2});
        auto model = std::make_shared<Model>();
        model->add_slot(triangle, material);
        auto* surface = scene->create_entity("Emissive triangle");
        surface->add_component<TransformComponent>();
        surface->add_component<MeshRendererComponent>()->set_model(model);
        EngineContext::asset()->save_asset(scene, path);
        return true;
    };

    std::vector<uint8_t> baseline;
    REQUIRE(test_utils::RenderTestApp::run(config, baseline));

    renderer->set_temporal_aa(true);
    config.create_scene_func = nullptr;
    config.max_frames = 16;
    config.capture_frame = 16;
    config.screenshot_path = (output / "taa-enabled.png").string();
    std::vector<uint8_t> antialiased;
    REQUIRE(test_utils::RenderTestApp::run(config, antialiased));

    const auto extent = renderer->get_swapchain()->get_extent();
    REQUIRE(baseline.size() == size_t(extent.width) * extent.height * 4);
    REQUIRE(antialiased.size() == baseline.size());

    const size_t interior = (size_t(extent.height * 3 / 5) * extent.width + extent.width / 2) * 4;
    const int red = baseline[interior];
    REQUIRE(red > 200);
    CHECK(std::abs(int(antialiased[interior]) - red) <= 2);
    CHECK(antialiased.front() == baseline.front());

    const auto partial_coverage = [&](const std::vector<uint8_t>& image) {
        size_t count = 0;
        for (size_t i = 0; i < image.size(); i += 4) {
            if (image[i] > 5 && image[i] < red - 5) ++count;
        }
        return count;
    };
    CHECK(partial_coverage(antialiased) > partial_coverage(baseline) + 100);
    test_utils::TestContext::reset();
}

namespace {

struct BistroTaaCaptureSpec {
    std::string variant;
    std::string title;
    std::string output_folder;
    test_utils::CameraTrack track;
    bool exterior = true;
};

void run_bistro_taa_sequence_test(const BistroTaaCaptureSpec& spec) {
    const auto engine_path = utils::get_engine_path();
    const auto scene_file = engine_path / "game/assets/bistro" / spec.variant / "scene.asset";
    if (!std::filesystem::is_regular_file(scene_file)) {
        SKIP("Bistro asset not found at " + scene_file.string() + "; import Bistro first");
    }

    test_utils::TestContext::reset();
    test_utils::ScopedGameProjectMount game_mount(engine_path / "game");

    auto* renderer = EngineContext::render_system();
    REQUIRE(renderer);
    REQUIRE(renderer->temporal_aa_ready());

    renderer->set_directional_shadows(spec.exterior);
    renderer->set_cluster_directional_shadows(false);
    renderer->set_virtual_directional_shadows(false);
    renderer->set_area_shadows(!spec.exterior);
    renderer->set_environment_lighting(true);
    renderer->set_transmission_reflection_probes(
        spec.exterior ? std::span<const Vec3>{} : std::span<const Vec3>{bistro::room_reflection_probes});
    renderer->set_display_exposure(spec.exterior ? bistro::exterior_display_exposure : 0.75f);
    renderer->set_diffuse_bounce_strength(spec.exterior ? 0.0f : 0.85f);
    renderer->set_ambient_occlusion_strength(spec.exterior ? 0.9f : 0.0f);
    renderer->set_distant_normal_filter(spec.exterior ? 1.0f : 0.0f);

    const int frame_count = spec.track.total_frames();
    REQUIRE(frame_count > 0);

    const auto out_dir = engine_path / "build/test-results" / spec.output_folder;
    const std::string virtual_path = "/Game/bistro/" + spec.variant + "/scene.asset";

    auto make_config = [&](const std::string& sub_dir) {
        test_utils::RenderTestApp::Config config;
        config.scene_path = virtual_path;
        config.max_frames = frame_count;
        config.capture_frame = 0;
        config.capture_start_frame = 1;
        config.capture_end_frame = frame_count;
        config.sequence_dir = out_dir / sub_dir;
        config.keep_captured_pixels = true;
        config.on_frame = spec.track.make_frame_callback();
        return config;
    };

    std::vector<test_utils::RenderTestApp::CapturedFrame> off_frames;
    renderer->set_temporal_aa(false);
    renderer->set_supersampling(false);
    REQUIRE(test_utils::RenderTestApp::run_sequence(make_config("off"), off_frames));
    REQUIRE(int(off_frames.size()) == frame_count);

    std::vector<test_utils::RenderTestApp::CapturedFrame> taa_frames;
    renderer->set_temporal_aa(true);
    renderer->set_supersampling(false);
    REQUIRE(test_utils::RenderTestApp::run_sequence(make_config("taa"), taa_frames));
    REQUIRE(int(taa_frames.size()) == frame_count);

    std::vector<test_utils::RenderTestApp::CapturedFrame> ssaa_frames;
    renderer->set_temporal_aa(false);
    renderer->set_supersampling(true);
    REQUIRE(test_utils::RenderTestApp::run_sequence(make_config("ssaa"), ssaa_frames));
    REQUIRE(int(ssaa_frames.size()) == frame_count);

    const uint32_t width = taa_frames.front().width;
    const uint32_t height = taa_frames.front().height;
    REQUIRE(width > 0);
    REQUIRE(height > 0);

    const auto samples = spec.track.sample_all();
    test_utils::SequenceViewerReport report;
    report.title = spec.title;
    report.subtitle = "Bistro " + spec.variant + " · TAA+CAS vs Off vs SSAA 2x2";
    report.width = width;
    report.height = height;
    report.samples = samples;

    test_utils::ViewerChannel ch_taa{"taa", "TAA + CAS", false, {}};
    test_utils::ViewerChannel ch_off{"off", "AA Off", false, {}};
    test_utils::ViewerChannel ch_ssaa{"ssaa", "SSAA 2x2", false, {}};
    test_utils::ViewerChannel ch_diff_taa_off{"diff_taa_off", "|TAA - Off| x4", true, {}};
    test_utils::ViewerChannel ch_diff_taa_ssaa{"diff_taa_ssaa", "|TAA - SSAA| x4", true, {}};
    test_utils::ViewerChannel ch_diff_temporal{"diff_temporal_taa", "|TAA[t] - TAA[t-1]| x4", true, {}};

    int cut_frame_index = -1;
    int static_end_index = -1;
    for (int i = 0; i < frame_count; ++i) {
        if (samples[size_t(i)].phase == "static_converge") static_end_index = i;
        if (i > 0 && samples[size_t(i)].expect_reset && cut_frame_index < 0) cut_frame_index = i;

        char filename[32];
        std::snprintf(filename, sizeof(filename), "frame_%03d.png", i);
        const std::string name(filename);

        ch_taa.relative_paths.push_back("taa/" + name);
        ch_off.relative_paths.push_back("off/" + name);
        ch_ssaa.relative_paths.push_back("ssaa/" + name);
        ch_diff_taa_off.relative_paths.push_back("diff_taa_off/" + name);
        ch_diff_taa_ssaa.relative_paths.push_back("diff_taa_ssaa/" + name);
        ch_diff_temporal.relative_paths.push_back("diff_temporal_taa/" + name);

        const auto& taa_px = taa_frames[size_t(i)].rgba;
        const auto& off_px = off_frames[size_t(i)].rgba;
        const auto& ssaa_px = ssaa_frames[size_t(i)].rgba;

        REQUIRE(test_utils::save_amplified_diff_png(out_dir / "diff_taa_off" / name, width, height, taa_px, off_px, 4));
        REQUIRE(test_utils::save_amplified_diff_png(out_dir / "diff_taa_ssaa" / name, width, height, taa_px, ssaa_px, 4));
        const auto& prev_taa_px = i > 0 ? taa_frames[size_t(i - 1)].rgba : taa_px;
        REQUIRE(test_utils::save_amplified_diff_png(out_dir / "diff_temporal_taa" / name, width, height, taa_px, prev_taa_px, 4));

        const auto taa_ssaa = test_utils::compute_frame_diff(taa_px, ssaa_px);
        const auto off_ssaa = test_utils::compute_frame_diff(off_px, ssaa_px);
        const auto taa_off = test_utils::compute_frame_diff(taa_px, off_px);

        test_utils::ViewerFrameMetrics m;
        m.taa_vs_ssaa_mae = taa_ssaa.mean_abs_error;
        m.taa_vs_ssaa_rmse = taa_ssaa.rmse;
        m.off_vs_ssaa_mae = off_ssaa.mean_abs_error;
        m.off_vs_ssaa_rmse = off_ssaa.rmse;
        m.taa_vs_off_mae = taa_off.mean_abs_error;
        if (i > 0) {
            m.taa_temporal_mae = test_utils::compute_frame_diff(taa_px, taa_frames[size_t(i - 1)].rgba).mean_abs_error;
            m.off_temporal_mae = test_utils::compute_frame_diff(off_px, off_frames[size_t(i - 1)].rgba).mean_abs_error;
        }
        report.metrics.push_back(m);
    }

    report.channels = {
        std::move(ch_taa),
        std::move(ch_off),
        std::move(ch_ssaa),
        std::move(ch_diff_taa_off),
        std::move(ch_diff_taa_ssaa),
        std::move(ch_diff_temporal),
    };
    REQUIRE(test_utils::export_sequence_viewer(out_dir, report));

    // Print concise frame-by-frame metrics summary for CLI inspection.
    std::printf("\n[Bistro TAA %s] Viewer: %s\n", spec.variant.c_str(), (out_dir / "viewer.html").string().c_str());
    std::printf("Frame | Phase              | TAA-SSAA MAE | Off-SSAA MAE | TAA-Off MAE | TAA Temp d\n");
    for (int i = 0; i < frame_count; ++i) {
        const auto& s = samples[size_t(i)];
        const auto& m = report.metrics[size_t(i)];
        std::printf("  %02d  | %-18s | %12.3f | %12.3f | %11.3f | %10.3f%s\n",
            i, s.phase.c_str(), m.taa_vs_ssaa_mae, m.off_vs_ssaa_mae, m.taa_vs_off_mae,
            m.taa_temporal_mae >= 0.0 ? m.taa_temporal_mae : 0.0,
            s.expect_reset ? " [RESET]" : "");
    }

    // Functional checks on recorded frames.
    for (int i = 0; i < frame_count; ++i) {
        const float brightness = test_utils::calculate_average_brightness(taa_frames[size_t(i)].rgba);
        CAPTURE(i, brightness);
        CHECK(brightness > 10.0f);
        CHECK(brightness < 245.0f);
    }
    if (static_end_index >= 2) {
        const double early_temporal = report.metrics[1].taa_temporal_mae;
        const double late_temporal = report.metrics[size_t(static_end_index)].taa_temporal_mae;
        CAPTURE(early_temporal, late_temporal);
        CHECK(late_temporal < early_temporal);
        CHECK(late_temporal < 3.0);
    }
    if (cut_frame_index > 0) {
        const double cut_vs_off = report.metrics[size_t(cut_frame_index)].taa_vs_off_mae;
        const double cut_vs_prev = report.metrics[size_t(cut_frame_index)].taa_temporal_mae;
        CAPTURE(cut_frame_index, cut_vs_off, cut_vs_prev);
        CHECK(cut_vs_prev > 10.0);
        CHECK(cut_vs_off < cut_vs_prev * 0.45);
    }

    CHECK_FALSE(EngineContext::rhi()->check_debug_messages("Bistro TAA sequence"));
}

} // namespace

TEST_CASE("Bistro exterior TAA multi-frame camera trajectory inspection", "[.][temporal_aa][bistro_taa][bistro_taa_exterior]") {
    test_utils::CameraPose start_pose{
        bistro::sources[0].camera_position,
        bistro::sources[0].camera_rotation,
        60.0f,
    };
    if (const char* override_view = std::getenv("BISTRO_TAA_VIEW")) {
        if (const auto parsed = test_utils::CameraPose::parse_look_at(override_view)) {
            start_pose = *parsed;
        }
    }
    // Smooth linear strafe + yaw pan (~0.12 m and ~0.8 deg per frame) to inspect
    // steady reprojection, edge stability, and disocclusion behind the foreground lamp post.
    const Transform start_xform(start_pose.position, Vec3::Ones(), start_pose.rotation);
    test_utils::CameraPose pan_end = start_pose;
    pan_end.position = start_pose.position + start_xform.right() * 1.2f;
    pan_end.rotation = start_pose.rotation + Vec3(0.0f, -8.0f, 0.0f);

    // Vespa reference view (~40 m away) triggers temporal history reset cleanly.
    const auto vespa_pose = test_utils::CameraPose::look_at(
        {-9.7f, 2.5f, -4.3f}, {-7.5f, 1.6f, 0.25f}, 45.0f);

    test_utils::CameraTrack track;
    track.hold("static_converge", 8, start_pose)
         .move_linear("pan_and_strafe", 10, start_pose, pan_end)
         .cut_to("camera_cut_reset", 6, vespa_pose);

    run_bistro_taa_sequence_test({
        "exterior",
        "Bistro Exterior · TAA Multi-Frame Inspector",
        "bistro-taa-exterior",
        std::move(track),
        true,
    });
}

TEST_CASE("Bistro wine room TAA multi-frame camera trajectory inspection", "[.][temporal_aa][bistro_taa][bistro_taa_wine]") {
    auto start_pose = test_utils::CameraPose::look_at(
        {-1.02765f, 3.07284f, 1.70362f}, {-0.03168f, 2.98466f, 1.71992f}, 38.42746f);
    if (const char* override_view = std::getenv("BISTRO_TAA_VIEW")) {
        if (const auto parsed = test_utils::CameraPose::parse_look_at(override_view)) {
            start_pose = *parsed;
        }
    }
    const Transform start_xform(start_pose.position, Vec3::Ones(), start_pose.rotation);
    test_utils::CameraPose pan_end = start_pose;
    pan_end.position = start_pose.position + start_xform.right() * 0.6f;
    pan_end.rotation = start_pose.rotation + Vec3(0.0f, -6.0f, 0.0f);

    // Second angle near the dining tables looking toward the bar (> 4 m away, triggers reset).
    const test_utils::CameraPose bar_pose{
        bistro::sources[2].camera_position,
        bistro::sources[2].camera_rotation,
        55.0f,
    };

    test_utils::CameraTrack track;
    track.hold("static_converge", 6, start_pose)
         .move_linear("pan_and_strafe", 6, start_pose, pan_end)
         .cut_to("camera_cut_reset", 4, bar_pose);

    run_bistro_taa_sequence_test({
        "interior_wine",
        "Bistro Wine Room · TAA Multi-Frame Inspector",
        "bistro-taa-wine",
        std::move(track),
        false,
    });
}
