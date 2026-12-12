#include "test/test_assertions.h"
#include <catch2/catch_approx.hpp>
#include "test/test_utils.h"
#include "engine/main/engine_context.h"
#include "engine/function/framework/world.h"
#include "engine/function/framework/scene.h"
#include "engine/function/framework/entity.h"
#include "engine/function/framework/component/transform_component.h"
#include "engine/function/framework/component/camera_component.h"
#include "engine/function/framework/component/skybox_component.h"
#include "engine/function/render/render_resource/skybox_material.h"
#include "engine/function/render/render_resource/texture.h"
#include "engine/function/render/render_system/render_system.h"
#include "engine/function/asset/asset_manager.h"
#include "engine/core/log/Log.h"
#include <DirectXPackedVector.h>
#include <algorithm>
#include <array>
#include <fstream>

/**
 * @file test/render/test_cosmic_skybox.cpp
 * @brief Rendering test for cosmic.jpg skybox
 */

DEFINE_LOG_TAG(LogCosmicSkybox, "CosmicSkybox");

static const std::string COSMIC_SCENE_PATH = "/Game/cosmic_skybox_scene.asset";

static bool create_cosmic_scene(const std::string& scene_path) {
    auto scene = std::make_shared<Scene>();
    
    // Camera - looking at different directions to see the skybox
    auto* cam_ent = scene->create_entity();
    auto* cam_trans = cam_ent->add_component<TransformComponent>();
    cam_trans->transform.set_position({0.0f, 0.0f, 0.0f});
    
    auto* cam = cam_ent->add_component<CameraComponent>();
    cam->set_fov(60.0f);
    
    // Create skybox entity
    auto* skybox_ent = scene->create_entity();
    auto* skybox_trans = skybox_ent->add_component<TransformComponent>();
    
    auto* skybox_comp = skybox_ent->add_component<SkyboxComponent>();
    
    // Load cosmic.jpg panorama texture
    auto panorama_texture = std::make_shared<Texture>("/Engine/textures/cosmic.jpg");
    if (!panorama_texture || !panorama_texture->texture_) {
        ERR(LogCosmicSkybox, "Failed to load cosmic.jpg");
        return false;
    }
    
    INFO(LogCosmicSkybox, "Loaded cosmic.jpg: {}x{}", 
         panorama_texture->texture_->mip_extent(0).width,
         panorama_texture->texture_->mip_extent(0).height);
    
    // Create skybox material
    auto material = std::make_shared<SkyboxMaterial>();
    material->set_intensity(1.0f);
    // Note: cube texture resolution is set in SkyboxComponent
    material->set_panorama_texture(panorama_texture);
    
    skybox_comp->set_material(material);
    skybox_comp->set_skybox_scale(1000.0f);
    
    INFO(LogCosmicSkybox, "Cosmic skybox scene created");
    
    EngineContext::asset()->save_asset(scene, scene_path);
    return true;
}

TEST_CASE("Cosmic Skybox Rendering", "[skybox]") {
    test_utils::TestContext::reset();
    
    REQUIRE(EngineContext::rhi() != nullptr);
    REQUIRE(EngineContext::render_system() != nullptr);
    REQUIRE(EngineContext::world() != nullptr);
    
    const auto cosmic_path = EngineContext::asset()->get_physical_path("/Engine/textures/cosmic.jpg");
    REQUIRE(cosmic_path);
    REQUIRE(std::filesystem::is_regular_file(*cosmic_path));

    test_utils::RenderTestApp::Config config;
    config.scene_path = COSMIC_SCENE_PATH;
    config.max_frames = 60;
    config.capture_frame = 30;
    config.create_scene_func = create_cosmic_scene;
    
    std::vector<uint8_t> screenshot;
    REQUIRE(test_utils::RenderTestApp::run(config, screenshot));
    CHECK(test_utils::calculate_average_brightness(screenshot) > 1.0f);

    test_utils::TestContext::reset();
}

TEST_CASE("Baked cube texture reload preserves the bytes of all six faces", "[skybox][asset_load]") {
    test_utils::TestContext::reset();
    constexpr uint32_t width = 5;
    constexpr uint32_t layers = 6;
    std::array<uint8_t, width * width * layers * 8> expected{};
    for (size_t i = 0; i < expected.size(); ++i) expected[i] = static_cast<uint8_t>(i * 17 + i / 8);

    auto cube = std::make_shared<Texture>(TextureType::TextureCube, FORMAT_R16G16B16A16_SFLOAT,
        Extent3D{width, width, 1}, layers, 1);
    REQUIRE(cube->texture_);
    cube->set_data(expected.data(), static_cast<uint32_t>(expected.size()));
    REQUIRE(cube->bake_cubemap());

    auto* assets = EngineContext::asset();
    const std::string path = "/Game/baked-skybox/cube.binasset";
    assets->save_asset(cube, path);
    assets->unload_asset(cube->get_uid());
    cube.reset();
    auto loaded = assets->load_asset<Texture>(path);
    REQUIRE(loaded);
    REQUIRE(loaded->texture_);
    REQUIRE(loaded->texture_view_);

    auto backend = EngineContext::rhi();
    auto readback = backend->create_buffer({.size = expected.size(), .memory_usage = MEMORY_USAGE_GPU_TO_CPU});
    REQUIRE(readback);
    auto command = backend->get_immediate_command();
    command->copy_texture_to_buffer(loaded->texture_, {TEXTURE_ASPECT_COLOR, 0, 0, layers}, readback, 0);
    command->flush();
    const auto* bytes = static_cast<const uint8_t*>(readback->map());
    REQUIRE(bytes);
    CHECK(std::equal(expected.begin(), expected.end(), bytes));
    readback->unmap();
    CHECK_FALSE(backend->check_debug_messages("baked cube round trip"));
    test_utils::TestContext::reset();
}

TEST_CASE("Falcor HDR panorama preserves orientation and linear radiance through a baked asset", "[skybox][asset_load]") {
    test_utils::TestContext::reset();
    const std::string source_path = "/Game/hdr-panorama/source.hdr";
    const std::string panorama_path = "/Game/hdr-panorama/panorama.binasset";
    const std::string cube_path = "/Game/hdr-panorama/cube.binasset";
    auto* assets = EngineContext::asset();
    const auto physical_path = assets->get_physical_path(source_path);
    REQUIRE(physical_path);
    std::filesystem::create_directories(physical_path->parent_path());
    {
        using RadiancePixel = std::array<uint8_t, 4>;
        constexpr RadiancePixel zenith{128, 0, 0, 132};
        constexpr RadiancePixel toward_sun{0, 128, 0, 133};
        constexpr RadiancePixel away_from_sun{0, 64, 0, 131};
        constexpr RadiancePixel nadir{0, 0, 64, 131};
        constexpr std::array<RadiancePixel, 16> image{
            zenith, zenith, zenith, zenith,
            away_from_sun, toward_sun, toward_sun, away_from_sun,
            away_from_sun, toward_sun, toward_sun, away_from_sun,
            nadir, nadir, nadir, nadir,
        };
        std::ofstream file(*physical_path, std::ios::binary);
        file << "#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n-Y 4 +X 4\n";
        file.write(reinterpret_cast<const char*>(image.data()), sizeof(image));
        REQUIRE(file.good());
    }
    auto panorama = std::make_shared<Texture>(source_path);
    REQUIRE(panorama->texture_);
    assets->save_asset(panorama, panorama_path);
    assets->unload_asset(panorama->get_uid());
    panorama = assets->load_asset<Texture>(panorama_path);
    REQUIRE(panorama);

    SkyboxMaterial material;
    material.set_panorama_texture(panorama);
    const PanoramaConversion conversion{PanoramaLayout::FalcorLeftHanded, Vec3::UnitZ(), 0.99f, 4.0f};
    REQUIRE(material.bake_cubemap(conversion));
    const auto cube = material.get_cube_texture();
    REQUIRE(cube);
    assets->save_asset(cube, cube_path);
    assets->unload_asset(cube->get_uid());
    const auto reloaded = assets->load_asset<Texture>(cube_path);
    REQUIRE(reloaded);
    REQUIRE(reloaded->texture_);

    const auto width = reloaded->texture_->mip_extent(0).width;
    const auto face_texels = size_t(width) * width;
    auto backend = EngineContext::rhi();
    auto readback = backend->create_buffer({.size = face_texels * 6 * 8, .memory_usage = MEMORY_USAGE_GPU_TO_CPU});
    REQUIRE(readback);
    auto command = backend->get_immediate_command();
    command->copy_texture_to_buffer(reloaded->texture_, {TEXTURE_ASPECT_COLOR, 0, 0, 6}, readback, 0);
    command->flush();
    const auto* pixels = static_cast<const uint16_t*>(readback->map());
    REQUIRE(pixels);
    const auto sample = [&](uint32_t face, size_t channel) {
        const size_t texel = face * face_texels + size_t(width / 2) * width + width / 2;
        return DirectX::PackedVector::XMConvertHalfToFloat(pixels[texel * 4 + channel]);
    };
    CHECK(sample(2, 0) == Catch::Approx(8.0f));
    CHECK(sample(3, 2) == Catch::Approx(2.0f));
    CHECK(sample(4, 1) == Catch::Approx(4.0f));
    CHECK(sample(5, 1) == Catch::Approx(2.0f));
    readback->unmap();
    CHECK_FALSE(backend->check_debug_messages("HDR panorama bake and reload"));
    test_utils::TestContext::reset();
}
