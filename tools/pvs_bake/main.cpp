#include "engine/core/utils/path_utils.h"
#include "engine/function/asset/asset_manager.h"
#include "engine/function/framework/component/mesh_renderer_component.h"
#include "engine/function/framework/component/transform_component.h"
#include "engine/function/framework/scene.h"
#include "engine/function/render/render_pass/draw_material.h"
#include "engine/function/render/render_resource/precomputed_visibility.h"
#include "engine/main/engine_context.h"
#include "plugins/pvs/pvs_plugin.h"

#include <Windows.h>

#include <algorithm>
#include <bit>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <limits>
#include <unordered_map>

namespace {

using pvs_plugin::Bounds;
using pvs_plugin::Point;
using pvs_plugin::Polygon;

static_assert(sizeof(Bounds) == 32 && sizeof(Polygon) == 80);
static_assert(pvs_plugin::near_guard == render::pvs_near_guard);

Point point(Vec3 value, float data = 0.0f) { return {value.x, value.y, value.z, data}; }

struct VulkanPlugin {
    HMODULE dll = nullptr;
    pvs_plugin::Bake run = nullptr;
    std::vector<uint32_t> spirv;

    ~VulkanPlugin() { if (dll) FreeLibrary(dll); }

    bool load() {
        std::wstring filename(32768, L'\0');
        const auto length = GetModuleFileNameW(nullptr, filename.data(), DWORD(filename.size()));
        if (!length || length == filename.size()) return false;
        filename.resize(length);
        const auto directory = std::filesystem::path(filename).parent_path();
        const auto library = directory / L"pvs_vulkan.dll";
        dll = LoadLibraryExW(library.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
        if (!dll) {
            std::fwprintf(stderr, L"Cannot load %ls (Win32 error %lu)\n", library.c_str(), GetLastError());
            return false;
        }
        run = reinterpret_cast<pvs_plugin::Bake>(GetProcAddress(dll, "bake_pvs_v1"));
        std::ifstream shader(directory / "pvs_conservative_raster.spv", std::ios::binary | std::ios::ate);
        const auto bytes = shader.tellg();
        if (!run || bytes <= 0 || bytes > 1024 * 1024 || bytes % sizeof(uint32_t) != 0) return false;
        spirv.resize(size_t(bytes) / sizeof(uint32_t));
        shader.seekg(0);
        return bool(shader.read(reinterpret_cast<char*>(spirv.data()), std::streamsize(bytes)));
    }

    bool bake(std::span<const Bounds> cells, std::span<const Bounds> targets, std::span<const Polygon> blockers,
              std::span<uint32_t> hidden) const {
        const pvs_plugin::BakeRequest request{pvs_plugin::abi_version, spirv.data(), uint32_t(spirv.size()),
            cells.data(), uint32_t(cells.size()), targets.data(), uint32_t(targets.size()),
            blockers.data(), uint32_t(blockers.size()), hidden.data()};
        char message[512]{};
        if (!run(&request, message, sizeof(message))) {
            std::fprintf(stderr, "PVS Vulkan bake failed: %s\n", message);
            return false;
        }
        std::printf("Vulkan device: %s\n", message);
        return true;
    }
};

Vec3 transformed(Vec3 vertex, const Mat4& transform) {
    return (Vec4(vertex.x, vertex.y, vertex.z, 1.0f) * transform).xyz();
}

struct Blocker {
    Polygon polygon;
    float area;
    uint32_t instance;
};

struct Triangle {
    std::array<uint32_t, 3> indices;
    Vec3 normal;
    float area;
};

struct SharedEdge { size_t triangle; uint32_t edge; };

void gather_blockers(const Mesh& mesh, const Mat4& model, int32_t side, uint32_t instance, std::vector<Blocker>& output) {
    constexpr float min_area = 0.2f;
    const auto& indices = mesh.get_indices();
    const auto& positions = mesh.get_positions();
    std::vector<Vec3> vertices;
    vertices.reserve(positions.size());
    for (const auto position : positions) vertices.push_back(transformed(position, model));
    std::vector<Triangle> triangles;
    const float side_selector = side == 1 ? 0.0f : float(side) * 0.5f;
    const auto append = [&](std::span<const uint32_t> polygon, Vec3 normal, float area) {
        Blocker blocker{.area = area, .instance = instance};
        for (size_t i = 0; i < polygon.size(); ++i) blocker.polygon.vertices[i] = point(vertices[polygon[i]]);
        blocker.polygon.vertices[0].w = side_selector;
        blocker.polygon.vertices[1].w = float(polygon.size());
        blocker.polygon.plane = point(normal, -normal.dot(vertices[polygon.front()]));
        output.push_back(blocker);
    };
    for (size_t i = 0; i + 2 < indices.size(); i += 3) {
        const std::array triangle{indices[i], indices[i + 1], indices[i + 2]};
        if (triangle[0] >= vertices.size() || triangle[1] >= vertices.size() || triangle[2] >= vertices.size()) continue;
        const auto a = vertices[triangle[0]];
        const auto normal = (vertices[triangle[1]] - a).cross(vertices[triangle[2]] - a);
        const float area = normal.length() * 0.5f;
        if (!(area >= min_area) || !std::isfinite(area)) continue;
        triangles.push_back({triangle, normal / (2.0f * area), area});
    }

    std::unordered_map<uint64_t, SharedEdge> edges;
    std::vector<bool> paired(triangles.size());
    const auto key = [](uint32_t from, uint32_t to) { return (uint64_t(from) << 32) | to; };
    for (size_t i = 0; i < triangles.size(); ++i) {
        const auto& triangle = triangles[i];
        for (uint32_t edge = 0; edge < 3; ++edge) {
            const auto u = triangle.indices[edge], v = triangle.indices[(edge + 1) % 3];
            const auto found = edges.find(key(v, u));
            if (found != edges.end() && !paired[found->second.triangle]) {
                const auto& other = triangles[found->second.triangle];
                const auto outside = other.indices[(found->second.edge + 2) % 3];
                if (outside != triangle.indices[(edge + 2) % 3] && triangle.normal.dot(other.normal) > 0.99999f &&
                    std::abs(triangle.normal.dot(vertices[outside] - vertices[u])) <= 0.00001f) {
                    const std::array quad{u, outside, v, triangle.indices[(edge + 2) % 3]};
                    bool convex = true;
                    for (size_t j = 0; j < quad.size(); ++j) {
                        const auto a = vertices[quad[j]], b = vertices[quad[(j + 1) % 4]], c = vertices[quad[(j + 2) % 4]];
                        convex &= (b - a).cross(c - b).dot(triangle.normal) > 0.00001f;
                    }
                    if (convex) {
                        append(quad, triangle.normal, triangle.area + other.area);
                        paired[i] = paired[found->second.triangle] = true;
                        break;
                    }
                }
            }
            edges.try_emplace(key(u, v), SharedEdge{i, edge});
        }
    }
    for (size_t i = 0; i < triangles.size(); ++i) {
        const auto& triangle = triangles[i];
        if (!paired[i]) append(triangle.indices, triangle.normal, triangle.area);
    }
}

Bounds target_bounds(const BoundingBox& local, const Mat4& model, bool enabled) {
    const auto local_extent = (local.max - local.min) * 0.5f;
    const auto center = transformed((local.min + local.max) * 0.5f, model);
    const auto extent = Vec3(
        std::abs(model.m[0][0]) * local_extent.x + std::abs(model.m[1][0]) * local_extent.y + std::abs(model.m[2][0]) * local_extent.z,
        std::abs(model.m[0][1]) * local_extent.x + std::abs(model.m[1][1]) * local_extent.y + std::abs(model.m[2][1]) * local_extent.z,
        std::abs(model.m[0][2]) * local_extent.x + std::abs(model.m[1][2]) * local_extent.y + std::abs(model.m[2][2]) * local_extent.z);
    return {point(center, enabled && center.allFinite() && extent.allFinite() ? 1.0f : 0.0f), point(extent)};
}

std::vector<Bounds> make_cells(const render::PvsGrid& grid) {
    std::vector<Bounds> cells;
    cells.reserve(grid.cell_count());
    const float half_size = 0.5f * grid.cell_size;
    // Enlarge slightly so rounding of grid endpoints can only make the bake less aggressive.
    const Vec3 extent(half_size + 0.001f, half_size + 0.001f, half_size + 0.001f);
    for (uint32_t z = 0; z < grid.dimensions[2]; ++z) {
        for (uint32_t y = 0; y < grid.dimensions[1]; ++y) {
            for (uint32_t x = 0; x < grid.dimensions[0]; ++x) {
                const Vec3 center(float((double(grid.origin[0]) + x + 0.5) * grid.cell_size),
                    float((double(grid.origin[1]) + y + 0.5) * grid.cell_size),
                    float((double(grid.origin[2]) + z + 0.5) * grid.cell_size));
                cells.push_back({point(center), point(extent)});
            }
        }
    }
    return cells;
}

bool self_test(const VulkanPlugin& plugin) {
    const Polygon wall{{{-2, -2, 2, -1}, {2, -2, 2, 4}, {2, 2, 2, 0}, {-2, 2, 2, 0}}, {0, 0, 1, -2}};
    const std::array cells{Bounds{{0, 0, 0.5f, 0}, {0.5f, 0.5f, 0.5f, 0}},
        Bounds{{0, 0, 3, 0}, {0.5f, 0.5f, 0.5f, 0}}};
    std::array<Bounds, 33> targets{};
    targets[0] = targets[32] = {{0, 0, 4, 1}, {0.2f, 0.2f, 0.2f, 0}};
    targets[1] = {{4, 0, 4, 1}, {0.7f, 0.2f, 0.1f, 0}};
    targets[2] = {{0, 0, 1.5f, 1}, {0.2f, 0.2f, 0.1f, 0}};
    std::array<uint32_t, 4> output{};
    if (!plugin.bake(cells, targets, std::span(&wall, 1), output)) return false;
    if (output != std::array{1u, 1u, 0u, 0u}) {
        std::fprintf(stderr, "Unexpected PVS readback: %u %u %u %u\n", output[0], output[1], output[2], output[3]);
        return false;
    }
    std::puts("Vulkan PVS self-test passed");
    return true;
}

bool bake_scene(const VulkanPlugin& plugin, const char* scene_path, const char* output_path, render::PvsGrid grid) {
    auto* assets = EngineContext::asset();
    assets->init(utils::get_engine_path() / "game");
    const auto scene = assets->load_asset<Scene>(scene_path);
    if (!scene) return false;
    std::vector<render::PvsRecord> records;
    std::vector<Bounds> targets;
    std::vector<int32_t> sides;
    std::vector<Blocker> candidates;
    for (auto* component : scene->get_components<MeshRendererComponent>()) {
        const auto model = component->get_model();
        const auto* transform = component->get_owner()->get_component<TransformComponent>();
        if (!model || !transform) continue;
        const auto world = transform->get_world_matrix();
        for (uint32_t i = 0; i < model->get_submesh_count(); ++i) {
            const auto mesh = model->get_mesh(i);
            if (!mesh) continue;
            const auto material_override = component->get_material(i);
            const auto material = material_override ? material_override : model->get_material(i);
            const auto snapshot = material ? std::optional(render::snapshot_material(*material)) : std::nullopt;
            const auto* draw_material = snapshot ? &*snapshot : nullptr;
            const uint64_t key = mesh->get_bone_indices().empty() ?
                render::pvs_instance_key(mesh->visibility_geometry_hash(), world) : 0;
            const auto side = key ? render::pvs_occluder_side(draw_material) : 0;
            if (side) gather_blockers(*mesh, world, side, uint32_t(records.size()), candidates);
            records.push_back({key, 0});
            sides.push_back(side);
            targets.push_back(target_bounds(mesh->get_bounding_box(), world, key && render::is_pvs_target(draw_material)));
        }
    }
    if (records.empty()) {
        std::fputs("No scene mesh batches to bake\n", stderr);
        return false;
    }
    std::stable_sort(candidates.begin(), candidates.end(), [](const auto& left, const auto& right) {
        return left.area > right.area;
    });
    constexpr size_t blocker_budget = 192;
    std::vector<Polygon> blockers;
    for (const auto& candidate : std::span(candidates).first((std::min)(blocker_budget, candidates.size()))) {
        blockers.push_back(candidate.polygon);
        records[candidate.instance].occluder_side = sides[candidate.instance];
    }
    const size_t words = (records.size() + 31) / 32;
    const auto cells = make_cells(grid);
    if (words > (128u * 1024 * 1024 / sizeof(uint32_t)) / cells.size()) {
        std::fputs("PVS result exceeds 128 MiB. Reduce the bake volume.\n", stderr);
        return false;
    }
    std::vector<uint32_t> hidden(cells.size() * words);
    std::printf("Baking %zu cells (%.3f m), %zu batches, %zu opaque polygons\n",
        cells.size(), grid.cell_size, records.size(), blockers.size());
    std::fflush(stdout);
    const auto start = std::chrono::steady_clock::now();
    if (!plugin.bake(cells, targets, blockers, hidden)) return false;
    size_t hidden_total = 0;
    for (const auto bits : hidden) hidden_total += std::popcount(bits);
    const auto elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    const auto asset = std::make_shared<render::PrecomputedVisibility>();
    asset->set_uid(UID::from_hash(output_path));
    if (!asset->set_data(scene->get_uid(), grid, std::move(records), std::move(hidden))) return false;
    const auto path = assets->get_physical_path(output_path);
    if (!path) return false;
    assets->save_asset(asset, output_path);
    assets->unload_asset(asset->get_uid());
    const auto round_trip = assets->load_asset<render::PrecomputedVisibility>(output_path);
    if (!round_trip || !round_trip->matches_scene(scene->get_uid())) return false;
    std::printf("Saved %s in %.2f s, mean %.2f hidden batches per cell\n",
        output_path, elapsed, double(hidden_total) / double(cells.size()));
    return true;
}

bool parse_float(const char* text, float& value) {
    const std::string_view token(text);
    const auto end = token.data() + token.size();
    const auto parsed = std::from_chars(token.data(), end, value);
    return parsed.ptr == end && parsed.ec == std::errc{} && std::isfinite(value);
}

std::optional<render::PvsGrid> parse_grid(int argc, char** argv) {
    if ((argc != 10 && argc != 12) || std::string_view(argv[3]) != "--bounds") return std::nullopt;
    render::PvsGrid grid;
    if (argc == 12 && (std::string_view(argv[10]) != "--cell-size" ||
        !parse_float(argv[11], grid.cell_size) || grid.cell_size < 0.1f || grid.cell_size > 1000.0f)) return std::nullopt;
    for (size_t i = 0; i < 3; ++i) {
        float minimum{}, maximum{};
        if (!parse_float(argv[4 + i], minimum) || !parse_float(argv[7 + i], maximum) || maximum <= minimum ||
            (std::max)(std::abs(minimum), std::abs(maximum)) > 10000.0f) return std::nullopt;
        const auto low = std::floor(double(minimum) / grid.cell_size);
        const auto high = std::ceil(double(maximum) / grid.cell_size);
        grid.origin[i] = int32_t(low);
        grid.dimensions[i] = uint32_t(high - low);
    }
    return grid.cell_count() ? std::optional(grid) : std::nullopt;
}

} // namespace

int main(int argc, char** argv) {
    if (argc == 2 && std::string_view(argv[1]) == "--self-test") {
        VulkanPlugin plugin;
        return plugin.load() && self_test(plugin) ? 0 : 1;
    }
    const auto grid = parse_grid(argc, argv);
    if (!grid || !std::string_view(argv[2]).starts_with("/Game/") ||
        !std::string_view(argv[2]).ends_with(".binasset") || std::string_view(argv[1]) == argv[2]) {
        std::fputs("Usage: pvs_bake <scene asset> <PVS .binasset> --bounds minX minY minZ maxX maxY maxZ [--cell-size 1]\n", stderr);
        return 2;
    }
    VulkanPlugin plugin;
    if (!plugin.load()) return 1;
    std::bitset<8> mode;
    mode.set(EngineContext::Asset);
    mode.set(EngineContext::SingleThread);
    EngineContext::init(mode);
    const bool success = bake_scene(plugin, argv[1], argv[2], *grid);
    EngineContext::exit();
    return success ? 0 : 1;
}
