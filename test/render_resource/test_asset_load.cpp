#include "test/test_assertions.h"
#include "test/test_utils.h"
#include "engine/core/os/thread_pool.h"
#include "engine/main/engine_context.h"
#include "engine/function/asset/asset_manager.h"
#include "engine/function/render/render_resource/mesh.h"
#include "engine/function/render/render_resource/model.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <fstream>
#include <iterator>
#include <sstream>

TEST_CASE("Native mesh archives reload compact attributes into correct GPU buffers", "[render_resource][asset_load]") {
    test_utils::TestContext::reset();
    const std::vector<Vec3> positions{{947.584961f, 416, -189.129379f},
        {637.587341f, 416, -726.066467f}, {637.587341f, 1036, -726.066467f}};
    const std::vector<Vec3> normals{{-0.5f, 0.125f, 1}, {-1, 0, 0.5f}, {0.25f, -0.5f, 1}};
    const std::vector<Vec4> tangents{{0.5f, -0.5f, 0.25f, -1}, {1, 0, 0, 1}, {-1, 0.5f, 0.125f, 1}};
    const std::vector<Vec2> uvs{{-0.125f, 2.5f}, {0, 1}, {0.5f, 0.25f}};
    const std::vector<uint32_t> indices{0, 1, 2};
    std::vector<uint8_t> expected;
    auto append = [&](const auto& values) {
        const auto* bytes = reinterpret_cast<const uint8_t*>(values.data());
        expected.insert(expected.end(), bytes, bytes + values.size() * sizeof(values[0]));
    };
    append(positions); append(normals); append(tangents); append(uvs); append(indices);
    auto* assets = EngineContext::asset();
    auto backend = EngineContext::rhi();
    for (const auto* filename : {"triangle.asset", "triangle.binasset", "legacy.binasset"}) {
        const std::string path = std::string("/Game/compact_mesh/") + filename;
        auto mesh = Mesh::Create(positions, normals, tangents, uvs, indices, "CompactMesh");
        assets->save_asset(mesh, path);
        const auto uid = mesh->get_uid();
        assets->unload_asset(uid);
        mesh.reset();
        const std::string original = "947.584961 416.000000 -189.129379";
        if (path.ends_with(".asset")) {
            // Human-edited legacy JSON can contain signs, exponents and whitespace.
            const auto physical = assets->get_physical_path(path);
            REQUIRE(physical);
            std::string encoded;
            { std::ifstream file(*physical); encoded.assign(std::istreambuf_iterator<char>(file), {}); }
            const auto offset = encoded.find(original);
            REQUIRE(offset != std::string::npos);
            encoded.replace(offset, original.size(), "+9.47584961e2\\t4.16e2  -1.89129379e2");
            { std::ofstream file(*physical); file << encoded; }
        } else if (path.ends_with("legacy.binasset")) {
            // Recreate the former vector archives, including a string larger than the reader's stack buffer.
            const auto physical = assets->get_physical_path(path);
            REQUIRE(physical);
            std::string encoded;
            { std::ifstream file(*physical, std::ios::binary); encoded.assign(std::istreambuf_iterator<char>(file), {}); }
            const uint64_t count = positions.size();
            std::string prefix(sizeof(uint64_t), '\xff');
            prefix.append(reinterpret_cast<const char*>(&count), sizeof(count));
            prefix.append(reinterpret_cast<const char*>(positions.data()), positions.size() * sizeof(Vec3));
            const auto offset = encoded.find(prefix);
            REQUIRE(offset != std::string::npos);
            const auto dense_size = 8 * sizeof(uint64_t) + expected.size() - indices.size() * sizeof(uint32_t);
            std::vector<std::string> position_text;
            for (const auto& position : positions) position_text.push_back(Utils::to_compact_string(position, 3));
            position_text.front().insert(0, 300, ' ');
            std::ostringstream legacy(std::ios::binary);
            cereal::BinaryOutputArchive archive(legacy);
            archive(position_text, normals, tangents, uvs, std::vector<Vec3>{}, std::vector<IVec4>{}, std::vector<Vec4>{});
            encoded.replace(offset, dense_size, legacy.str());
            { std::ofstream file(*physical, std::ios::binary); file.write(encoded.data(), encoded.size()); }
        }
        auto loaded = assets->load_asset<Mesh>(uid);
        REQUIRE(loaded);
        REQUIRE(loaded->get_vertex_buffer());
        REQUIRE(loaded->get_index_buffer());
        const auto vertex = loaded->get_vertex_buffer();
        const std::array sources{vertex->position_buffer_, vertex->normal_buffer_, vertex->tangent_buffer_,
            vertex->tex_coord_buffer_, loaded->get_index_buffer()->buffer_};
        REQUIRE(std::all_of(sources.begin(), sources.end(), [](const auto& buffer) { return bool(buffer); }));
        auto readback = backend->create_buffer({.size = expected.size(), .memory_usage = MEMORY_USAGE_GPU_TO_CPU});
        REQUIRE(readback);
        const auto command = backend->get_immediate_command();
        size_t offset = 0;
        for (const auto& source : sources) {
            command->copy_buffer(source, 0, readback, offset, source->get_info().size);
            offset += source->get_info().size;
        }
        command->flush();
        auto* result = readback->map();
        REQUIRE(result);
        CHECK(offset == expected.size());
        CHECK(std::memcmp(result, expected.data(), expected.size()) == 0);
        readback->unmap();
    }
    CHECK_FALSE(backend->check_debug_messages("compact native mesh loading"));
    test_utils::TestContext::reset();
}

TEST_CASE("Model loading submits the final partial batch of mesh uploads", "[render_resource][asset_load][dx12]") {
    test_utils::TestContext::reset();
    auto* assets = EngineContext::asset();
    auto model = std::make_shared<Model>();
    std::array<float, 31> expected{};
    for (size_t index = 0; index < expected.size(); ++index) {
        const float x = static_cast<float>(index + 1);
        expected[index] = x;
        const auto name = "BatchMesh" + std::to_string(index);
        auto mesh = Mesh::Create({{x, 0, 0}, {x, 1, 0}, {x, 0, 1}}, {}, {}, {}, {0, 1, 2}, name);
        assets->save_asset(mesh, "/Game/upload_batch/" + name + ".binasset");
        model->add_slot(mesh, nullptr);
        assets->unload_asset(mesh->get_uid());
    }
    const std::string path = "/Game/upload_batch/model.binasset";
    assets->save_asset(model, path);
    assets->unload_asset(model->get_uid());
    model.reset();

    std::shared_ptr<Model> loaded;
    SECTION("The calling thread reads independent dependency headers in parallel") {
        loaded = assets->load_asset<Model>(path);
    }
    SECTION("A pool worker can load the same dependency graph inline") {
        loaded = EngineContext::thread_pool()->enqueue([&] { return assets->load_asset<Model>(path); }).get();
    }
    REQUIRE(loaded);
    REQUIRE(loaded->get_slot_count() == expected.size());
    auto backend = EngineContext::rhi();
    auto queue = backend->get_queue({QUEUE_TYPE_GRAPHICS, 0});
    auto pool = backend->create_command_pool({queue});
    auto command = backend->create_command_context(pool);
    auto fence = backend->create_fence(false);
    auto readback = backend->create_buffer({.size = sizeof(expected), .memory_usage = MEMORY_USAGE_GPU_TO_CPU});
    REQUIRE(command);
    REQUIRE(fence);
    REQUIRE(readback);
    command->begin_command();
    for (uint32_t index = 0; index < loaded->get_slot_count(); ++index) {
        auto vertices = loaded->get_vertex_buffer(index);
        REQUIRE(vertices);
        REQUIRE(vertices->position_buffer_);
        command->copy_buffer(vertices->position_buffer_, 0, readback, index * sizeof(float), sizeof(float));
    }
    command->end_command();
    const std::array commands{command};
    REQUIRE(queue->submit(commands, fence));
    fence->wait();
    auto* result = readback->map();
    REQUIRE(result);
    CHECK(std::memcmp(result, expected.data(), sizeof(expected)) == 0);
    readback->unmap();
    CHECK_FALSE(backend->check_debug_messages("batched mesh upload"));
    test_utils::TestContext::reset();
}

TEST_CASE("A cooked model reads its mesh from a standalone asset pack", "[render_resource][asset_load][asset_pack]") {
    test_utils::TestContext::reset();
    auto* assets = EngineContext::asset();
    const std::string model_path = "/Game/asset_pack/model.asset";
    auto model = std::make_shared<Model>();
    const std::vector<Vec3> positions{{-1, 0, 0}, {1, 0, 0}, {0, 1, 0}};
    const std::vector<uint32_t> indices{0, 1, 2};
    auto mesh = Mesh::Create(positions, {}, {}, {}, indices, "Packed triangle");
    model->add_slot(mesh, nullptr);
    assets->save_asset(model, model_path);
    const auto project = test_utils::TestContext::project_dir();
    const auto pack = project / "model.assetpack";
    REQUIRE(assets->cook_game_pack(model_path, pack));

    AssetManager runtime;
    const auto standalone = project / "packed_project";
    runtime.init(standalone, pack);
    REQUIRE(runtime.uses_game_pack());
    const auto uid = runtime.get_uid_by_path(model_path);
    REQUIRE(uid == model->get_uid());
    const auto tasks = runtime.enqueue_load_task(uid);
    REQUIRE(tasks.size() == 2);
    const auto loaded_mesh = std::dynamic_pointer_cast<Mesh>(tasks.front().get());
    REQUIRE(loaded_mesh);
    CHECK(loaded_mesh->get_uid() == mesh->get_uid());
    CHECK(loaded_mesh->get_indices() == indices);
    const auto& loaded_positions = loaded_mesh->get_positions();
    REQUIRE(loaded_positions.size() == positions.size());
    CHECK(std::memcmp(loaded_positions.data(), positions.data(), positions.size() * sizeof(Vec3)) == 0);
    const auto loaded_model = std::dynamic_pointer_cast<Model>(tasks.back().get());
    REQUIRE(loaded_model);
    CHECK(loaded_model->get_uid() == uid);
    test_utils::TestContext::reset();
}
