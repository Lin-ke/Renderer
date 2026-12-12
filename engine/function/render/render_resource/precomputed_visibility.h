#pragma once

#include "engine/function/asset/asset.h"
#include "engine/core/math/math.h"

#include <array>
#include <span>

namespace render {

struct DrawBatch;
struct DrawMaterial;

inline constexpr float pvs_near_guard = 0.25f;

struct PvsGrid {
    std::array<int32_t, 3> origin{};
    std::array<uint32_t, 3> dimensions{};
    float cell_size = 1.0f;

    size_t cell_count() const;
    std::optional<size_t> lookup(Vec3 position) const;

    template<class Archive>
    void serialize(Archive& ar) {
        ar(origin[0], origin[1], origin[2], dimensions[0], dimensions[1], dimensions[2], cell_size);
    }
};

struct PvsRecord {
    uint64_t key = 0;
    int32_t occluder_side = 0; // 0 = target only, 1 = two-sided, -2/+2 = negative/positive eye side

    template<class Archive>
    void serialize(Archive& ar) { ar(key, occluder_side); }
};

uint64_t pvs_instance_key(uint64_t geometry_hash, const Mat4& model);
int32_t pvs_occluder_side(const DrawMaterial* material);
bool is_pvs_target(const DrawMaterial* material);

class PrecomputedVisibility final : public Asset {
public:
    std::string_view get_asset_type_name() const override { return "Precomputed Visibility"; }
    AssetType get_asset_type() const override { return AssetType::PrecomputedVisibility; }

    bool set_data(const UID& scene, PvsGrid grid, std::vector<PvsRecord> records, std::vector<uint32_t> hidden);
    bool matches_scene(const UID& scene) const { return valid_ && scene_ == scene; }
    size_t apply(Vec3 camera, std::span<DrawBatch> batches) const;
    void on_load() override;

private:
    static constexpr uint32_t format_version = 1;
    uint32_t version_ = format_version;
    UID scene_ = UID::empty();
    PvsGrid grid_;
    std::vector<PvsRecord> records_;
    std::vector<uint32_t> hidden_;
    bool valid_ = false;

    friend class cereal::access;
    template<class Archive>
    void serialize(Archive& ar) {
        ar(cereal::base_class<Asset>(this), version_, scene_, grid_, records_, hidden_);
    }
};

} // namespace render
