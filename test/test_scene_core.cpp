#include "test/test_assertions.h"
#include <catch2/catch_approx.hpp>
#include "test/test_utils.h"
#include "engine/main/engine_context.h"
#include "engine/function/framework/scene.h"
#include "engine/function/framework/entity.h"
#include "engine/function/framework/component/transform_component.h"
#include "engine/function/framework/component/mesh_renderer_component.h"
#include "engine/function/framework/component/camera_component.h"
#include "engine/function/framework/component/directional_light_component.h"
#include "engine/function/render/render_resource/model.h"
#include "engine/function/render/render_resource/material.h"
#include "engine/function/asset/asset_manager.h"

#include <filesystem>
#include <fstream>
#include <iterator>

/**
 * @file test_scene_core.cpp
 * @brief Core scene tests including serialization and dependency management.
 */

TEST_CASE("Scene dependencies round-trip through native assets", "[scene]") {
    test_utils::TestContext::reset();
    auto* assets = EngineContext::asset();
    REQUIRE(assets);
    const auto directory = assets->get_physical_path("/Game/scene_dependency_roundtrip");
    REQUIRE(directory);
    std::filesystem::create_directories(*directory);

    auto scene = std::make_shared<Scene>();
    scene->set_uid(UID::generate());
    const auto scene_path = "/Game/scene_dependency_roundtrip/" + scene->get_uid().to_string() + ".asset";
    auto* camera_entity = scene->create_entity("Camera");
    camera_entity->add_component<TransformComponent>()->transform.set_position({0, 1, 3});
    camera_entity->add_component<CameraComponent>()->set_fov(60.0f);
    auto* light_entity = scene->create_entity("Sun");
    light_entity->add_component<TransformComponent>();
    light_entity->add_component<DirectionalLightComponent>()->set_intensity(1.5f);

    auto mesh = Mesh::Create({{0, 0, 0}, {1, 0, 0}, {0, 1, 0}}, {}, {}, {}, {2, 1, 0});
    auto material = std::make_shared<PBRMaterial>();
    auto model = Model::Create(mesh, material);
    auto override_material = std::make_shared<PBRMaterial>();
    override_material->set_roughness(0.25f);
    auto* model_entity = scene->create_entity("Triangle");
    model_entity->add_component<TransformComponent>()->transform.set_scale({0.5f, 0.5f, 0.5f});
    auto* renderer = model_entity->add_component<MeshRendererComponent>();
    renderer->set_model(model);
    renderer->set_material(override_material, 0);
    assets->save_asset(scene, scene_path);

    SECTION("Metadata fields can be reordered in edited scene JSON") {
        const auto physical = assets->get_physical_path(scene_path);
        REQUIRE(physical);
        std::string json;
        {
            std::ifstream input(*physical, std::ios::binary);
            json.assign(std::istreambuf_iterator<char>(input), {});
        }
        const auto uid_start = json.find("    \"uid\":");
        REQUIRE(uid_start != std::string::npos);
        const auto uid_end = json.find('\n', uid_start);
        REQUIRE(uid_end != std::string::npos);
        const auto uid_line = json.substr(uid_start, uid_end - uid_start + 1);
        json.erase(uid_start, uid_line.size());
        const auto payload_start = json.find("\n    \"asset\":");
        REQUIRE(payload_start != std::string::npos);
        json.insert(payload_start + 1, uid_line);
        std::ofstream output(*physical, std::ios::binary);
        REQUIRE(static_cast<bool>(output << json));
    }
    SECTION("Metadata fields use the native archive order") {}

    for (const AssetRef& asset : {AssetRef(scene), AssetRef(model), AssetRef(mesh), AssetRef(material),
            AssetRef(override_material)}) {
        REQUIRE_FALSE(asset->get_uid().is_empty());
        assets->unload_asset(asset->get_uid());
    }

    const auto loaded = assets->load_asset<Scene>(scene_path);
    REQUIRE(loaded);
    CHECK(loaded != scene);
    REQUIRE(loaded->entities_.size() == 3);
    REQUIRE(loaded->get_camera());
    CHECK(loaded->get_camera()->get_fov() == 60.0f);
    REQUIRE(loaded->get_directional_light());
    CHECK(loaded->get_directional_light()->get_intensity() == 1.5f);

    const auto renderers = loaded->get_components<MeshRendererComponent>();
    REQUIRE(renderers.size() == 1);
    const auto loaded_model = renderers.front()->get_model();
    REQUIRE(loaded_model);
    CHECK(loaded_model != model);
    CHECK(loaded_model->get_uid() == model->get_uid());
    REQUIRE(loaded_model->get_slot_count() == 1);
    REQUIRE(loaded_model->get_mesh(0));
    CHECK(loaded_model->get_mesh(0)->get_uid() == mesh->get_uid());
    CHECK(loaded_model->get_mesh(0)->get_indices() == mesh->get_indices());
    REQUIRE(loaded_model->get_material(0));
    CHECK(loaded_model->get_material(0)->get_uid() == material->get_uid());
    const auto loaded_override = std::dynamic_pointer_cast<PBRMaterial>(renderers.front()->get_material());
    REQUIRE(loaded_override);
    CHECK(loaded_override->get_uid() == override_material->get_uid());
    CHECK(loaded_override->get_roughness() == 0.25f);
    auto* transform = renderers.front()->get_owner()->get_component<TransformComponent>();
    REQUIRE(transform);
    CHECK(transform->transform.get_scale().x == 0.5f);

    test_utils::TestContext::reset();
}

TEST_CASE("An intact scene header lets asset discovery proceed before payload validation", "[scene][asset_load]") {
    test_utils::TestContext::reset();
    auto* assets = EngineContext::asset();
    const auto dependency = std::make_shared<Scene>();
    dependency->set_uid(UID::generate());
    assets->save_asset(dependency, "/Game/header_prefix/dependency.asset");

    const auto uid = UID::generate();
    const std::string path = "/Game/header_prefix/incomplete.asset";
    const auto physical = assets->get_physical_path(path);
    REQUIRE(physical);
    {
        std::ofstream output(*physical, std::ios::binary);
        output << "{\"uid\":\"" << uid.to_string() << "\",\"deps\":[\""
            << dependency->get_uid().to_string() << "\"],\"asset\":{";
        REQUIRE(output.good());
    }

    AssetManager reader;
    reader.init(test_utils::TestContext::project_dir());
    REQUIRE(reader.get_uid_by_path(path) == uid);
    const auto futures = reader.enqueue_load_task(uid);
    REQUIRE(futures.size() == 2);
    const auto loaded_dependency = futures.front().get();
    REQUIRE(loaded_dependency);
    CHECK(loaded_dependency->get_uid() == dependency->get_uid());
    CHECK_FALSE(futures.back().get());
    std::filesystem::remove(*physical);
    test_utils::TestContext::reset();
}

TEST_CASE("A cooked scene restores reflected camera and hierarchy transforms", "[scene][asset_load][asset_pack]") {
    test_utils::TestContext::reset();
    auto* assets = EngineContext::asset();
    std::string path;
    SECTION("JSON scene authored with compact transform fields") { path = "/Game/asset_pack/camera.asset"; }
    SECTION("Binary scene with reflected component properties") { path = "/Game/asset_pack/camera.binasset"; }
    auto scene = std::make_shared<Scene>();
    const std::string camera_name = "Camera \"A\" \\ Floor";
    auto* camera_entity = scene->create_entity(camera_name);
    auto* transform = camera_entity->add_component<TransformComponent>();
    transform->transform.set_position({0, 2, -8});
    transform->transform.set_rotation(Vec3{10, -25, 0});
    const auto expected_front = transform->transform.front();
    camera_entity->add_component<CameraComponent>()->set_fov(52.0f);
    auto child = std::make_unique<Entity>();
    child->add_component<TransformComponent>()->transform.set_scale({2, 3, 4});
    camera_entity->add_child(std::move(child));
    assets->save_asset(scene, path);

    const auto project = test_utils::TestContext::project_dir();
    const auto pack = project / "camera.assetpack";
    REQUIRE(assets->cook_game_pack(path, pack));

    AssetManager runtime;
    runtime.init(project / "packed_camera_project", pack);
    const auto loaded = runtime.load_asset<Scene>(path);
    REQUIRE(loaded);
    REQUIRE(loaded->entities_.size() == 1);
    CHECK(loaded->entities_.front()->get_name() == camera_name);
    const auto* camera = loaded->get_camera();
    REQUIRE(camera);
    CHECK(camera->get_fov() == 52.0f);
    CHECK(camera->get_position().y == 2.0f);
    CHECK(camera->get_position().z == -8.0f);
    CHECK(camera->get_front().dot(expected_front) == Catch::Approx(1.0f).margin(0.00001f));
    const auto& children = loaded->entities_.front()->get_children();
    REQUIRE(children.size() == 1);
    const auto* child_transform = children.front()->get_component<TransformComponent>();
    REQUIRE(child_transform);
    CHECK(child_transform->transform.get_scale().y == 3.0f);
    test_utils::TestContext::reset();
}

TEST_CASE("Cyclic asset dependencies finish with failed load results", "[scene][asset_load]") {
    test_utils::TestContext::reset();
    auto* assets = EngineContext::asset();
    const auto first = UID::generate();
    const auto second = UID::generate();
    const auto write_asset = [&](const UID& uid, const UID& dependency) {
        auto scene = std::make_shared<Scene>();
        scene->set_uid(uid);
        const auto path = "/Game/cyclic_dependencies/" + uid.to_string() + ".asset";
        assets->save_asset(scene, path);
        const auto physical = assets->get_physical_path(path);
        REQUIRE(physical);
        std::string json;
        {
            std::ifstream input(*physical, std::ios::binary);
            json.assign(std::istreambuf_iterator<char>(input), {});
        }
        const auto deps = json.find("\"deps\":");
        REQUIRE(deps != std::string::npos);
        const auto start = json.find('[', deps);
        const auto end = json.find(']', start);
        REQUIRE(end != std::string::npos);
        json.replace(start + 1, end - start - 1, "\"" + dependency.to_string() + "\"");
        std::ofstream output(*physical, std::ios::binary);
        REQUIRE(static_cast<bool>(output << json));
    };
    write_asset(first, second);
    write_asset(second, first);

    AssetManager reader;
    reader.init(test_utils::TestContext::project_dir());
    const auto futures = reader.enqueue_load_task(first);
    REQUIRE(futures.size() == 2);
    CHECK_FALSE(futures.front().get());
    CHECK_FALSE(futures.back().get());

    test_utils::TestContext::reset();
}

TEST_CASE("Scene Serialization", "[scene]") {
    test_utils::TestContext::reset();
    auto* assets = EngineContext::asset();
    REQUIRE(assets);
    const auto directory = assets->get_physical_path("/Game/scene_transform_roundtrip");
    REQUIRE(directory);
    std::filesystem::create_directories(*directory);
    const auto uid = UID::generate();
    const auto scene_path = "/Game/scene_transform_roundtrip/" + uid.to_string() + ".asset";
    {
        auto scene = std::make_shared<Scene>();
        scene->set_uid(uid);
        auto entity = scene->create_entity();
        
        auto transform_comp = entity->add_component<TransformComponent>();
        transform_comp->transform.set_position({10.0f, 20.0f, 30.0f});
        transform_comp->transform.set_scale({2.0f, 2.0f, 2.0f});

        assets->save_asset(scene, scene_path);
        assets->unload_asset(uid);
    }

    {
        auto loaded_scene = assets->load_asset<Scene>(scene_path);

        REQUIRE(loaded_scene != nullptr);
        REQUIRE(loaded_scene->entities_.size() == 1);

        auto* entity = loaded_scene->entities_[0].get();
        auto transform_comp = entity->get_component<TransformComponent>();
        
        REQUIRE(transform_comp != nullptr);

        auto pos = transform_comp->transform.get_position();
        CHECK(pos.x == (10.0f));
        CHECK(pos.y == (20.0f));
        CHECK(pos.z == (30.0f));

        auto scale = transform_comp->transform.get_scale();
        CHECK(scale.x == (2.0f));
        CHECK(scale.y == (2.0f));
        CHECK(scale.z == (2.0f));
    }
    test_utils::TestContext::reset();
}
