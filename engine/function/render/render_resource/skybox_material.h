#pragma once

#include "engine/function/render/render_resource/material.h"
#include "engine/function/render/render_resource/panorama_converter.h"
#include "engine/function/render/render_resource/texture.h"
#include "engine/function/render/render_resource/shader.h"
#include "engine/function/asset/asset_macros.h"
#include <cereal/access.hpp>
#include <memory>

/**
 * @brief Skybox material for rendering environment cubemap
 * 
 * SkyboxMaterial loads a baked cubemap or converts a source panorama on demand.
 */
class SkyboxMaterial : public Material {
public:
    SkyboxMaterial();
    virtual ~SkyboxMaterial() override;

    virtual std::string_view get_asset_type_name() const override { return "Skybox Material Asset"; }
    virtual MaterialType get_material_type() const override { return MaterialType::Skybox; }

    // Skybox parameters
    void set_intensity(float intensity) { intensity_ = intensity; }
    float get_intensity() const { return intensity_; }
    
    // Panorama texture (input - equirectangular 2D texture)
    void set_panorama_texture(TextureRef texture);
    TextureRef get_panorama_texture() const;
    TextureRef get_cube_texture() const;
    bool bake_cubemap(const PanoramaConversion& conversion = {});
    
    // Ensure cube texture is up-to-date (called before rendering)
    // Returns true if cube texture is ready for rendering
    bool ensure_cube_texture_ready();
    bool is_cube_texture_ready() const;
    
    // Check if cube texture needs to be regenerated
    bool is_cube_texture_dirty() const { return !is_cube_texture_ready(); }
    
    // Mark cube texture as dirty (force regeneration)
    void mark_cube_texture_dirty() { cube_texture_dirty_ = true; }

    void traverse_deps(std::function<void(AssetRef)> callback) const override;

    friend class cereal::access;
    template <class Archive>
    void serialize(Archive& ar) {
        ar(cereal::base_class<Material>(this));
        // The existing archive slot can reference a panorama or a baked cubemap.
        ar(cereal::make_nvp("panorama_texture_", environment_texture_uid_));
        ar(cereal::make_nvp("intensity", intensity_));
        ar(cereal::make_nvp("cube_texture_resolution", cube_texture_resolution_));
    }

protected:
    void load_asset_deps() override;
    void save_asset_deps() override;
    // Generate cube texture from panorama using GPU
    void update_cube_texture(const PanoramaConversion& conversion = {});

    TextureRef environment_texture_;
    UID environment_texture_uid_;
    float intensity_ = 1.0f;
    uint32_t cube_texture_resolution_ = 512;  // Resolution of generated cubemap
    
    // Runtime state (not serialized)
    bool cube_texture_dirty_ = true;
    TextureRef cube_texture_;  // Generated at runtime
    
    // Panorama converter (lazy initialized)
    std::unique_ptr<PanoramaConverter> converter_;
};

using SkyboxMaterialRef = std::shared_ptr<SkyboxMaterial>;

CEREAL_REGISTER_TYPE(SkyboxMaterial)
CEREAL_REGISTER_POLYMORPHIC_RELATION(Material, SkyboxMaterial)
