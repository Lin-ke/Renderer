#pragma once

#include "engine/function/render/rhi/rhi_structs.h"
#include "engine/function/render/rhi/rhi.h"
#include "engine/function/asset/asset.h"
#include "engine/core/math/extent.h"
#include "engine/core/reflect/math_reflect.h"
#include <cstdint>
#include <atomic>
#include <vector>
#include <string>
#include <memory>
#include <span>
#include <cereal/access.hpp>
#include <cereal/types/vector.hpp>
#include <cereal/types/string.hpp>

enum class TextureType {
    Texture2D = 0,
    Texture2DArray,
    TextureCube,
    Texture3D,
    MaxEnum
};

class Texture : public Asset {
public:
    Texture(const std::string& path, RHIFormat format = FORMAT_R8G8B8A8_SRGB);
    Texture(const std::vector<std::string>& paths, TextureType type, RHIFormat format = FORMAT_R8G8B8A8_SRGB);
    Texture(TextureType type, RHIFormat format, Extent3D extent, uint32_t array_layer = 1, uint32_t mip_levels = 0);
    ~Texture();

    virtual std::string_view get_asset_type_name() const override { return "Texture Asset"; }
    virtual AssetType get_asset_type() const override { return AssetType::Texture; }

    virtual void on_load() override;
    virtual void on_save() override;

    TextureType get_texture_type() { return texture_type_; }
    const std::string& get_name() const { return name_; }
    void set_name(const std::string& name);

    RHITextureRef texture_;
    RHITextureViewRef texture_view_;

    void set_data(void* data, uint32_t size);
    bool bake_cubemap();

    uint32_t texture_id_ = 0;

    friend class cereal::access;
    template <class Archive>
    void serialize(Archive& ar) {
        ar(cereal::base_class<Asset>(this));
        ar(cereal::make_nvp("name", name_));
        ar(cereal::make_nvp("paths", paths_));
        ar(cereal::make_nvp("texture_type", texture_type_));
        ar(cereal::make_nvp("format", format_));
        ar(cereal::make_nvp("extent", extent_));
        ar(cereal::make_nvp("mip_levels", mip_levels_));
        ar(cereal::make_nvp("array_layer", array_layer_));
        ar(cereal::make_nvp("image_data", image_data_));
    }

protected:
    std::string name_ = "";
    std::vector<std::string> paths_;
    std::vector<std::vector<uint8_t>> image_data_;  // BCZ1 payloads or legacy source images
    TextureType texture_type_;
    RHIFormat format_;
    Extent3D extent_;
    uint32_t mip_levels_;
    uint32_t array_layer_;

    void init_rhi(RHIFormat gpu_format);
    bool upload_bc(RHIFormat gpu_format, Extent3D extent, uint32_t mip_levels,
        std::span<const uint8_t> blocks);
    void load_from_file();
    void load_from_image_data();
    void capture_image_data();     // Read image files into image_data_
    void ensure_virtual_paths();   // Convert physical paths to virtual paths before saving

private:
    friend class AssetManager;
    struct PreparedUpload;
    static constexpr uint64_t prepared_upload_budget = 64ull * 1024 * 1024;
    uint64_t upload_preparation_size() const;
    void prepare_device_upload();
    bool is_baked_cubemap() const;
    size_t baked_cubemap_size() const;
    void load_baked_cubemap(std::span<const uint8_t> bytes, bool batch_uploads);
    void discard_failed_upload();
    Texture();

    std::unique_ptr<PreparedUpload> prepared_upload_;
    std::atomic<bool> prepared_device_upload_ = false;
    
public:
    // Constructor for internal use (e.g., PanoramaConverter) that skips init_rhi
    // Use this when you need to set texture_ and texture_view_ manually
    enum SkipInit { SkipInitTag };
    Texture(SkipInit, TextureType type, RHIFormat format, Extent3D extent, uint32_t array_layer = 1, uint32_t mip_levels = 0);
};
using TextureRef = std::shared_ptr<Texture>;
