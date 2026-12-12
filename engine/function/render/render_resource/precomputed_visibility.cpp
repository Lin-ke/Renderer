#include "engine/function/render/render_resource/precomputed_visibility.h"
#include "engine/function/render/render_pass/draw_material.h"

#include <bit>
#include <cmath>
#include <cereal/archives/binary.hpp>
#include <cereal/archives/json.hpp>

namespace render {

size_t PvsGrid::cell_count() const {
    if (!(cell_size > 0.0f) || !std::isfinite(cell_size)) return 0;
    constexpr size_t max_cells = 250000;
    size_t count = 1;
    for (const auto size : dimensions) {
        if (!size || size > max_cells / count) return 0;
        count *= size;
    }
    return count;
}

std::optional<size_t> PvsGrid::lookup(Vec3 position) const {
    if (!position.allFinite()) return std::nullopt;
    const std::array values{position.x, position.y, position.z};
    std::array<size_t, 3> index{};
    for (size_t axis = 0; axis < index.size(); ++axis) {
        const double cell = std::floor(double(values[axis]) / cell_size) - origin[axis];
        if (cell < 0 || cell >= dimensions[axis]) return std::nullopt;
        index[axis] = size_t(cell);
    }
    return (index[2] * dimensions[1] + index[1]) * dimensions[0] + index[0];
}

uint64_t pvs_instance_key(uint64_t geometry_hash, const Mat4& model) {
    if (!geometry_hash) return 0;
    for (const auto& row : model.m) {
        for (const auto value : row) {
            if (!std::isfinite(value)) return 0;
            geometry_hash = (geometry_hash ^ (value == 0.0f ? 0u : std::bit_cast<uint32_t>(value))) * 1099511628211ull;
        }
    }
    return geometry_hash ? geometry_hash : 1;
}

int32_t pvs_occluder_side(const DrawMaterial* material) {
    if (!material || !(material->pass_mask & PASS_MASK_DEFERRED_PASS) || (material->pass_mask & PASS_MASK_NPR_FORWARD) ||
        !material->pbr || material->transmission ||
        material->pbr->alpha_clip != 0.0f) return 0;
    if (material->cull_mode == CULL_MODE_NONE) return 1;
    return material->cull_mode == CULL_MODE_BACK ? -2 : 2;
}

bool is_pvs_target(const DrawMaterial* material) {
    return material && !material->transmission && (material->pass_mask & (PASS_MASK_DEFERRED_PASS | PASS_MASK_NPR_FORWARD));
}

bool PrecomputedVisibility::set_data(const UID& scene, PvsGrid grid, std::vector<PvsRecord> records,
                                     std::vector<uint32_t> hidden) {
    scene_ = scene;
    grid_ = grid;
    records_ = std::move(records);
    hidden_ = std::move(hidden);
    on_load();
    if (valid_) mark_dirty();
    return valid_;
}

void PrecomputedVisibility::on_load() {
    const auto cells = grid_.cell_count();
    const auto words = records_.size() / 32 + (records_.size() % 32 != 0);
    valid_ = version_ == format_version && !scene_.is_empty() && cells && words &&
        hidden_.size() / cells == words && hidden_.size() % cells == 0;
}

size_t PrecomputedVisibility::apply(Vec3 camera, std::span<DrawBatch> batches) const {
    if (!valid_ || batches.size() != records_.size()) return 0;
    for (size_t i = 0; i < batches.size(); ++i) {
        const auto& baked = records_[i];
        if (!baked.occluder_side) continue;
        const auto& batch = batches[i];
        if (!batch.vertex_buffer || !batch.index_buffer || !batch.index_count ||
            pvs_occluder_side(batch.material_snapshot.get()) != baked.occluder_side ||
            pvs_instance_key(batch.pvs_geometry_hash, batch.model_matrix) != baked.key) return 0;
    }
    const auto cell = grid_.lookup(camera);
    const auto stride = records_.size() / 32 + (records_.size() % 32 != 0);
    const auto* words = cell ? hidden_.data() + *cell * stride : nullptr;
    size_t removed = 0;
    for (size_t i = 0; i < batches.size(); ++i) {
        auto& batch = batches[i];
        batch.pvs_occluder = records_[i].occluder_side != 0;
        if (!words || !(words[i / 32] & (1u << (i % 32)))) continue;
        if (!is_pvs_target(batch.material_snapshot.get()) || !records_[i].key ||
            pvs_instance_key(batch.pvs_geometry_hash, batch.model_matrix) != records_[i].key) continue;
        batch.pvs_visible = false;
        ++removed;
    }
    return removed;
}

} // namespace render

CEREAL_REGISTER_TYPE(render::PrecomputedVisibility)
CEREAL_REGISTER_POLYMORPHIC_RELATION(Asset, render::PrecomputedVisibility)
