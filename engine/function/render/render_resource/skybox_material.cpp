#include "engine/function/render/render_resource/skybox_material.h"
#include "engine/function/render/render_resource/panorama_converter.h"
#include "engine/core/log/Log.h"
#include "engine/main/engine_context.h"
#include "engine/function/render/render_system/render_system.h"
#include <format>

DEFINE_LOG_TAG(LogSkyboxMaterial, "SkyboxMaterial");

SkyboxMaterial::SkyboxMaterial() {
    // Skybox uses special pipeline states
    set_render_queue(10000);              // Render last
    set_render_pass_mask(PASS_MASK_FORWARD_PASS);
    set_cull_mode(CULL_MODE_NONE);        // No culling - we see inside the cube
    set_depth_test(true);                 // Enable depth test
    set_depth_write(false);               // No depth write - skybox is at infinity
    set_depth_compare(COMPARE_FUNCTION_LESS_EQUAL);
    set_use_for_depth_pass(false);        // Don't render in depth pass
    set_cast_shadow(false);               // Skybox doesn't cast shadows
}

SkyboxMaterial::~SkyboxMaterial() {
    // cube_texture_ will be released automatically
}

void SkyboxMaterial::set_panorama_texture(TextureRef texture) {
    if (texture && texture->get_texture_type() != TextureType::Texture2D) {
        ERR(LogSkyboxMaterial, "SkyboxMaterial panorama requires a 2D equirectangular texture!");
        return;
    }
    
    if (environment_texture_ != texture) {
        environment_texture_ = std::move(texture);
        cube_texture_.reset();
        cube_texture_dirty_ = true;
        mark_dirty();
    }
}

TextureRef SkyboxMaterial::get_panorama_texture() const {
    if (environment_texture_ && environment_texture_->get_texture_type() == TextureType::Texture2D)
        return environment_texture_;
    return nullptr;
}

TextureRef SkyboxMaterial::get_cube_texture() const {
    if (environment_texture_ && environment_texture_->get_texture_type() == TextureType::TextureCube)
        return environment_texture_;
    return cube_texture_;
}

bool SkyboxMaterial::is_cube_texture_ready() const {
    const auto cube = get_cube_texture();
    return cube && cube->texture_ && cube->texture_view_ && (cube == environment_texture_ || !cube_texture_dirty_);
}

bool SkyboxMaterial::ensure_cube_texture_ready() {
    if (is_cube_texture_ready()) return true;
    if (!get_panorama_texture()) return false;
    update_cube_texture();
    return is_cube_texture_ready();
}

bool SkyboxMaterial::bake_cubemap(const PanoramaConversion& conversion) {
    auto panorama = get_panorama_texture();
    if (!panorama) return is_cube_texture_ready();

    bool baked = false;
    EngineContext::run_device_task([&] {
        update_cube_texture(conversion);
        if (!is_cube_texture_ready() || !cube_texture_->bake_cubemap()) return;
        const auto uid = panorama->get_uid();
        if (!uid.is_empty()) {
            const auto& direction = conversion.sun_direction;
            cube_texture_->set_uid(UID::from_hash(std::format("{}:cubemap-v2:{}:{}:{:.9g}:{:.9g}:{:.9g}:{:.9g}:{:.9g}",
                uid.to_string(), cube_texture_resolution_, static_cast<uint32_t>(conversion.layout), direction.x,
                direction.y, direction.z, conversion.sun_cone_cosine, conversion.sun_radiance_limit)));
        }
        environment_texture_ = std::move(cube_texture_);
        converter_.reset();
        mark_dirty();
        baked = true;
    });
    return baked;
}

void SkyboxMaterial::traverse_deps(std::function<void(AssetRef)> callback) const {
    AssetLogic::visit(callback, environment_texture_);
}

void SkyboxMaterial::load_asset_deps() {
    AssetLogic::load(environment_texture_, environment_texture_uid_);
}

void SkyboxMaterial::save_asset_deps() {
    AssetLogic::sync(environment_texture_, environment_texture_uid_);
}

void SkyboxMaterial::update_cube_texture(const PanoramaConversion& conversion) {
    auto panorama = get_panorama_texture();
    if (!panorama) return;
    
    auto rhi = EngineContext::rhi();
    if (!rhi) {
        return;
    }
    
    // Initialize converter if needed
    if (!converter_) {
        converter_ = std::make_unique<PanoramaConverter>();
        if (!converter_->init()) {
            ERR(LogSkyboxMaterial, "Failed to initialize PanoramaConverter");
            converter_.reset();
            return;
        }
    }
    
    // Perform conversion
    cube_texture_ = converter_->convert(panorama, cube_texture_resolution_, conversion);
    
    if (cube_texture_) {
        cube_texture_dirty_ = false;
        INFO(LogSkyboxMaterial, "Cube texture updated from panorama (resolution: {})", cube_texture_resolution_);
    } else {
        ERR(LogSkyboxMaterial, "Failed to convert panorama to cubemap");
    }
}
