#include "engine/function/render/render_resource/texture.h"
#include "engine/function/render/render_resource/image_decode.h"
#include "engine/main/engine_context.h"
#include "engine/core/log/Log.h"
#include "engine/function/asset/asset_manager.h"
#include "engine/core/utils/profiler.h"
#include <zstd.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <cstring>
#include <fstream>
#include <filesystem>
#include <variant>

DECLARE_LOG_TAG(LogRenderResource);
DEFINE_LOG_TAG(LogRenderResource, "RenderResource");

namespace {
// The existing image_data entry contains a BCZ1 header followed by one Zstd
// frame of tightly packed BC mip blocks. Older entries hold source images.
constexpr uint32_t bc_zstd_magic = 0x315a4342;
using BcHeader = std::array<uint32_t, 5>; // magic, format, width, height, mip count
constexpr std::array<uint8_t, 4> baked_cubemap_magic{'C', 'U', 'B', '1'};
constexpr uint32_t cubemap_faces = 6;
constexpr uint32_t rgba16f_texel_bytes = 8;
std::atomic<uint64_t> prepared_upload_bytes = 0;

bool is_bc_payload(std::span<const uint8_t> bytes) {
    return bytes.size() >= 4 && std::memcmp(bytes.data(), "BCZ1", 4) == 0;
}

bool compress_bc_dds(std::vector<uint8_t>& bytes, RHIFormat requested) {
    const auto image = decode_dds_bc(bytes, requested);
    if (!image) return false;
    const BcHeader header{bc_zstd_magic, image->format, image->extent.width, image->extent.height, image->mip_levels};
    std::vector<uint8_t> encoded(sizeof(header) + ZSTD_compressBound(image->blocks.size()));
    const size_t size = ZSTD_compress(encoded.data() + sizeof(header), encoded.size() - sizeof(header),
        image->blocks.data(), image->blocks.size(), 1);
    if (ZSTD_isError(size)) return false;
    std::memcpy(encoded.data(), header.data(), sizeof(header));
    encoded.resize(sizeof(header) + size);
    bytes = std::move(encoded);
    return true;
}

std::optional<BcImage> read_bc_payload(std::span<const uint8_t> bytes) {
    PROFILE_SCOPE("Texture::decode_bc_payload");
    BcHeader header{};
    if (bytes.size() <= sizeof(header)) return std::nullopt;
    std::memcpy(header.data(), bytes.data(), sizeof(header));
    BcImage image{static_cast<RHIFormat>(header[1]), {header[2], header[3], 1}, header[4], {}};
    if (!valid_bc_layout(image.format, image.extent, image.mip_levels)) return std::nullopt;
    size_t size = 0;
    for (uint32_t mip = 0; mip < image.mip_levels; ++mip) size += bc_mip_size(image.format, image.extent, mip);
    const auto payload = bytes.subspan(sizeof(header));
    if (ZSTD_getFrameContentSize(payload.data(), payload.size()) != size) return std::nullopt;
    image.blocks.resize(size);
    if (ZSTD_decompress(image.blocks.data(), size, payload.data(), payload.size()) != size) return std::nullopt;
    return image;
}

bool reserve_prepared_upload_bytes(uint64_t bytes, uint64_t budget) {
    if (!bytes || bytes > budget) return false;
    auto used = prepared_upload_bytes.load(std::memory_order_relaxed);
    while (used <= budget - bytes) {
        if (prepared_upload_bytes.compare_exchange_weak(used, used + bytes, std::memory_order_relaxed)) return true;
    }
    return false;
}

} // namespace

struct Texture::PreparedUpload {
    explicit PreparedUpload(uint64_t bytes) : reserved_bytes(bytes) {}
    ~PreparedUpload() { prepared_upload_bytes.fetch_sub(reserved_bytes, std::memory_order_relaxed); }
    const uint64_t reserved_bytes;
    std::variant<BcImage, DecodedImage> image;
};

Texture::Texture() = default;

TextureViewType texture_type_to_view_type(TextureType type) {
    switch (type) {
        case TextureType::Texture2D: return VIEW_TYPE_2D;
        case TextureType::Texture2DArray: return VIEW_TYPE_2D_ARRAY;
        case TextureType::TextureCube: return VIEW_TYPE_CUBE;
        case TextureType::Texture3D: return VIEW_TYPE_3D;
        default: 
            assert(false && "Invalid TextureType");
            return VIEW_TYPE_2D;
    }
}

void Texture::set_name(const std::string& name) {
    name_ = name;
    if (texture_ && EngineContext::rhi()) {
        EngineContext::run_device_task([&] { EngineContext::rhi()->set_name(texture_, name); });
    }
}

Texture::Texture(const std::string& virtual_path, RHIFormat format)
    : texture_type_(TextureType::Texture2D), format_(format), array_layer_(1) {
    paths_.push_back(virtual_path);
    name_ = std::filesystem::path(virtual_path).filename().string();
    set_uid(UID::from_hash(virtual_path));
    load_from_file();
}

Texture::Texture(const std::vector<std::string>& paths, TextureType type, RHIFormat format)
    : texture_type_(type), format_(format), array_layer_((uint32_t)paths.size()) {
    paths_ = paths;
    if (!paths.empty()) {
        name_ = std::filesystem::path(paths[0]).filename().string();
    }
    load_from_file();
}

Texture::Texture(TextureType type, RHIFormat format, Extent3D extent, uint32_t array_layer, uint32_t mip_levels)
    : texture_type_(type), format_(format), extent_(extent), array_layer_(array_layer) {
    mip_levels_ = mip_levels == 0 ? extent.mip_size() : mip_levels;
    init_rhi(format_);
}

Texture::Texture(SkipInit, TextureType type, RHIFormat format, Extent3D extent, uint32_t array_layer, uint32_t mip_levels)
    : texture_type_(type), format_(format), extent_(extent), array_layer_(array_layer) {
    mip_levels_ = mip_levels == 0 ? extent.mip_size() : mip_levels;
    // Skip init_rhi() - caller is responsible for setting texture_ and texture_view_
}

Texture::~Texture() {
}

void Texture::on_load() {
    PROFILE_SCOPE("Texture::on_load");
    if (!image_data_.empty()) {
        load_from_image_data();
    } else if (paths_.size() > 0) {
        load_from_file();
    } else {
        init_rhi(format_);
    }
}

void Texture::on_save() {
    PROFILE_SCOPE("Texture::on_save");
    ensure_virtual_paths();
    if (image_data_.empty() && !paths_.empty()) {
        capture_image_data();
    }
    if (texture_type_ == TextureType::Texture2D && array_layer_ == 1 && image_data_.size() == 1) {
        compress_bc_dds(image_data_.front(), format_);
    }
}

void Texture::ensure_virtual_paths() {
    if (!EngineContext::asset()) {
        return;
    }
    
    for (auto& path : paths_) {
        // If path is already a virtual path, skip
        if (EngineContext::asset()->is_virtual_path(path)) {
            continue;
        }
        
        // Try to convert physical path to virtual path
        auto virtual_path_opt = EngineContext::asset()->get_virtual_path(path);
        if (virtual_path_opt) {
            path = virtual_path_opt->string();
        }
        // If conversion fails, keep the original path (will likely fail to load on other machines)
    }
}

void Texture::init_rhi(RHIFormat gpu_format) {
    if (!EngineContext::rhi()) {
        return;
    }
    EngineContext::run_device_task([&] {
        ResourceType resource_type = (texture_type_ == TextureType::TextureCube) ?
            (RESOURCE_TYPE_TEXTURE_CUBE | RESOURCE_TYPE_TEXTURE) : RESOURCE_TYPE_TEXTURE;

        if (is_rw_format(gpu_format)) {
            resource_type |= RESOURCE_TYPE_RW_TEXTURE;
        }

        if (is_depth_format(gpu_format)) {
            resource_type |= RESOURCE_TYPE_DEPTH_STENCIL;
        }

        TextureAspectFlags aspects = TEXTURE_ASPECT_COLOR;
        if (is_depth_stencil_format(gpu_format)) {
            aspects = TEXTURE_ASPECT_DEPTH_STENCIL;
        } else if (is_depth_format(gpu_format)) {
            aspects = TEXTURE_ASPECT_DEPTH;
        } else if (is_stencil_format(gpu_format)) {
            aspects = TEXTURE_ASPECT_STENCIL;
        }

        RHITextureInfo info = {};
        info.format = gpu_format;
        info.extent = extent_;
        info.array_layers = array_layer_;
        info.mip_levels = mip_levels_;
        info.memory_usage = MEMORY_USAGE_GPU_ONLY;
        info.type = resource_type;
        info.creation_flag = TEXTURE_CREATION_NONE;

        texture_ = EngineContext::rhi()->create_texture(info);
        if (!texture_) {
            return;
        }

        if (!name_.empty()) {
            EngineContext::rhi()->set_name(texture_, name_);
        }

        RHITextureViewInfo view_info = {};
        view_info.texture = texture_;
        view_info.format = gpu_format;
        view_info.view_type = texture_type_to_view_type(texture_type_);
        view_info.subresource = { aspects, 0, mip_levels_, 0, array_layer_ };

        texture_view_ = EngineContext::rhi()->create_texture_view(view_info);

        // Register with RenderResourceManager for bindless ID if available
        if (EngineContext::render_resource()) {
            BindlessResourceInfo res_info = {};
            res_info.texture_view = texture_view_;
            texture_id_ = EngineContext::render_resource()->allocate_bindless_id(res_info, BINDLESS_SLOT_TEXTURE_2D);
            INFO(LogRenderResource, "Allocated texture ID: {} for {}", texture_id_, name_);
        }
    });
}

void Texture::load_from_file() {
    PROFILE_SCOPE("Texture::load_from_file");
    if (texture_type_ == TextureType::TextureCube && paths_.size() != 6) {
        ERR(LogRenderResource, "Wrong file num with texture type cube!");
        return;
    }
    if (texture_type_ == TextureType::Texture3D) {
        ERR(LogRenderResource, "3D texture file is not supported for now!");
        return;
    }

    // Read all image files into image_data_ for later embedding
    image_data_.clear();
    for (uint32_t i = 0; i < (uint32_t)paths_.size(); ++i) {
        std::string physical_path = paths_[i];
        if (EngineContext::asset()) {
            auto path_opt = EngineContext::asset()->get_physical_path(paths_[i]);
            if (path_opt) {
                physical_path = path_opt->string();
            }
        }

        std::ifstream file(physical_path, std::ios::binary | std::ios::ate);
        if (!file.is_open()) {
            ERR(LogRenderResource, "Failed to open texture file: {}", physical_path);
            image_data_.push_back({});
            continue;
        }

        std::streamsize size = file.tellg();
        file.seekg(0, std::ios::beg);
        std::vector<uint8_t> buffer(size);
        if (!file.read(reinterpret_cast<char*>(buffer.data()), size)) {
            ERR(LogRenderResource, "Failed to read texture file: {}", physical_path);
            image_data_.push_back({});
            continue;
        }

        image_data_.push_back(std::move(buffer));
    }

    // Upload from image_data_ to GPU
    if (texture_type_ == TextureType::Texture2D && array_layer_ == 1 && image_data_.size() == 1) {
        compress_bc_dds(image_data_.front(), format_);
    }
    load_from_image_data();
}

bool Texture::upload_bc(RHIFormat gpu_format, Extent3D extent, uint32_t mip_levels,
    std::span<const uint8_t> blocks) {
    extent_ = extent;
    mip_levels_ = mip_levels;
    init_rhi(gpu_format);
    if (!texture_ || !texture_view_) {
        discard_failed_upload();
        return false;
    }

    auto command = EngineContext::rhi()->get_immediate_command();
    const TextureSubresourceRange range{TEXTURE_ASPECT_COLOR, 0, mip_levels, 0, 1};
    command->texture_barrier({texture_, RESOURCE_STATE_UNDEFINED, RESOURCE_STATE_TRANSFER_DST, range});
    for (uint32_t mip = 0; mip < mip_levels; ++mip) {
        const auto mip_size = bc_mip_size(gpu_format, extent, mip);
        if (mip_size > blocks.size() ||
            !command->upload_texture(blocks.first(mip_size), texture_, {TEXTURE_ASPECT_COLOR, mip, 0, 1})) {
            discard_failed_upload();
            return false;
        }
        blocks = blocks.subspan(mip_size);
    }
    command->texture_barrier({texture_, RESOURCE_STATE_TRANSFER_DST, RESOURCE_STATE_SHADER_RESOURCE, range});
    return true;
}

void Texture::discard_failed_upload() {
    if (auto* render_resource = EngineContext::render_resource()) {
        render_resource->release_bindless_id(texture_id_, BINDLESS_SLOT_TEXTURE_2D);
    }
    texture_id_ = 0;
    texture_view_.reset();
    texture_.reset();
}

size_t Texture::baked_cubemap_size() const {
    if (texture_type_ != TextureType::TextureCube || format_ != FORMAT_R16G16B16A16_SFLOAT ||
        mip_levels_ != 1 || array_layer_ != cubemap_faces || extent_.depth != 1 ||
        extent_.width != extent_.height || !extent_.width || extent_.width > 16384) return 0;
    return size_t(extent_.width) * extent_.height * cubemap_faces * rgba16f_texel_bytes;
}

bool Texture::bake_cubemap() {
    PROFILE_SCOPE("Texture::bake_cubemap");
    auto backend = EngineContext::rhi();
    const auto size = baked_cubemap_size();
    if (!backend || !texture_ || !texture_view_ || !size) return false;

    std::vector<uint8_t> baked;
    EngineContext::run_device_task([&] {
        auto readback = backend->create_buffer({.size = size + baked_cubemap_magic.size(),
            .memory_usage = MEMORY_USAGE_GPU_TO_CPU});
        if (!readback) return;
        auto command = backend->get_immediate_command();
        command->copy_texture_to_buffer(texture_, {TEXTURE_ASPECT_COLOR, 0, 0, cubemap_faces},
            readback, baked_cubemap_magic.size());
        command->texture_barrier({texture_, RESOURCE_STATE_TRANSFER_SRC, RESOURCE_STATE_SHADER_RESOURCE,
            {TEXTURE_ASPECT_COLOR, 0, 1, 0, cubemap_faces}});
        command->flush();
        baked = readback->snapshot_data();
    });
    if (baked.size() != size + baked_cubemap_magic.size()) return false;
    std::copy(baked_cubemap_magic.begin(), baked_cubemap_magic.end(), baked.begin());
    image_data_.clear();
    image_data_.push_back(std::move(baked));
    mark_dirty();
    return true;
}

void Texture::load_baked_cubemap(std::span<const uint8_t> bytes, bool batch_uploads) {
    const auto size = baked_cubemap_size();
    if (!size || size != bytes.size()) {
        ERR(LogRenderResource, "Invalid baked cubemap payload for '{}'", name_);
        return;
    }

    EngineContext::run_device_task([&] {
        init_rhi(format_);
        if (!texture_ || !texture_view_) {
            discard_failed_upload();
            return;
        }
        auto command = EngineContext::rhi()->get_immediate_command();
        const TextureSubresourceRange range{TEXTURE_ASPECT_COLOR, 0, 1, 0, cubemap_faces};
        command->texture_barrier({texture_, RESOURCE_STATE_UNDEFINED, RESOURCE_STATE_TRANSFER_DST, range});
        if (command->upload_texture(bytes, texture_, {TEXTURE_ASPECT_COLOR, 0, 0, cubemap_faces})) {
            command->texture_barrier({texture_, RESOURCE_STATE_TRANSFER_DST, RESOURCE_STATE_SHADER_RESOURCE, range});
        } else {
            ERR(LogRenderResource, "Failed to upload baked cubemap '{}'", name_);
            discard_failed_upload();
        }
        command->finish_asset_upload(batch_uploads);
    });
}

bool Texture::is_baked_cubemap() const {
    return image_data_.size() == 1 && image_data_.front().size() >= baked_cubemap_magic.size() &&
        std::equal(baked_cubemap_magic.begin(), baked_cubemap_magic.end(), image_data_.front().begin());
}

uint64_t Texture::upload_preparation_size() const {
    if (image_data_.size() != 1) return 0;
    const auto& bytes = image_data_.front();
    if (is_bc_payload(bytes)) {
        if (bytes.size() <= sizeof(BcHeader)) return 0;
        const auto size = ZSTD_getFrameContentSize(bytes.data() + sizeof(BcHeader), bytes.size() - sizeof(BcHeader));
        return size <= prepared_upload_budget ? size : 0;
    }
    const auto size = peek_hdr_rgba_size(bytes);
    return size <= prepared_upload_budget ? size : 0;
}

void Texture::prepare_device_upload() {
    if (is_baked_cubemap()) {
        prepared_device_upload_ = true;
        return;
    }
    const auto size = upload_preparation_size();
    if (!reserve_prepared_upload_bytes(size, prepared_upload_budget)) return;
    auto prepared = std::make_unique<PreparedUpload>(size);
    const auto& bytes = image_data_.front();
    if (is_bc_payload(bytes)) {
        auto image = read_bc_payload(bytes);
        if (!image) return;
        prepared->image = std::move(*image);
    } else {
        PROFILE_SCOPE("Texture::decode_hdr_payload");
        auto image = decode_image_rgba(bytes);
        if (!image || image->pixels.size() != size) return;
        prepared->image = std::move(*image);
    }
    prepared_upload_ = std::move(prepared);
    prepared_device_upload_ = true;
}

void Texture::load_from_image_data() {
    PROFILE_SCOPE("Texture::load_from_image_data");
    if (image_data_.empty() || !EngineContext::rhi()) return;
    const bool batch_uploads = AssetManager::is_upload_batch_active();
    if (is_baked_cubemap()) {
        const auto bytes = std::span<const uint8_t>(image_data_.front()).subspan(baked_cubemap_magic.size());
        load_baked_cubemap(bytes, batch_uploads);
        return;
    }

    struct Layer {
        uint32_t index;
        DecodedImage image;
    };
    std::vector<Layer> layers;
    const auto prepared = std::move(prepared_upload_);
    for (uint32_t i = 0; i < image_data_.size(); ++i) {
        const auto& bytes = image_data_[i];
        if (bytes.empty()) continue;
        if (is_bc_payload(bytes)) {
            const auto* prepared_bc = prepared ? std::get_if<BcImage>(&prepared->image) : nullptr;
            std::optional<BcImage> decoded;
            if (!prepared_bc) decoded = read_bc_payload(bytes);
            const auto* bc = prepared_bc ? prepared_bc : decoded ? &*decoded : nullptr;
            bool uploaded = false;
            if (bc) {
                EngineContext::run_device_task([&] {
                    uploaded = upload_bc(bc->format, bc->extent, bc->mip_levels, bc->blocks);
                    EngineContext::rhi()->get_immediate_command()->finish_asset_upload(batch_uploads);
                });
            }
            if (!uploaded) ERR(LogRenderResource, "Failed to upload embedded BC texture '{}'", name_);
            return;
        }
        auto* prepared_rgba = prepared ? std::get_if<DecodedImage>(&prepared->image) : nullptr;
        auto decoded = prepared_rgba ? std::optional<DecodedImage>(std::move(*prepared_rgba)) : decode_image_rgba(bytes);
        if (!decoded) {
            ERR(LogRenderResource, "Failed to decode embedded image data[{}]", i);
            continue;
        }
        layers.push_back({i, std::move(*decoded)});
    }
    if (layers.empty()) return;
    const bool hdr = layers.front().image.hdr;
    if (std::any_of(layers.begin(), layers.end(), [hdr](const auto& layer) { return layer.image.hdr != hdr; })) {
        ERR(LogRenderResource, "Cannot mix HDR and LDR layers in texture '{}'", name_);
        return;
    }

    EngineContext::run_device_task([&] {
        auto backend = EngineContext::rhi();
        extent_ = {layers.front().image.width, layers.front().image.height, 1};
        mip_levels_ = extent_.mip_size();
        if (hdr) format_ = FORMAT_R32G32B32A32_SFLOAT;
        init_rhi(format_);
        if (!texture_ || !texture_view_) {
            discard_failed_upload();
            return;
        }

        auto command = backend->get_immediate_command();
        for (const auto& layer : layers) {
            command->texture_barrier({texture_, RESOURCE_STATE_UNDEFINED, RESOURCE_STATE_TRANSFER_DST,
                                      {TEXTURE_ASPECT_COLOR, 0, mip_levels_, layer.index, 1}});
            if (!command->upload_texture(layer.image.pixels, texture_, {TEXTURE_ASPECT_COLOR, 0, layer.index, 1})) {
                ERR(LogRenderResource, "Failed to upload texture '{}' layer {}", name_, layer.index);
                discard_failed_upload();
                command->finish_asset_upload(batch_uploads);
                return;
            }
        }

        const TextureSubresourceRange range{TEXTURE_ASPECT_COLOR, 0, mip_levels_, 0, array_layer_};
        command->texture_barrier({texture_, RESOURCE_STATE_TRANSFER_DST, RESOURCE_STATE_TRANSFER_SRC, range});
        command->generate_mips(texture_);
        command->texture_barrier({texture_, RESOURCE_STATE_TRANSFER_SRC, RESOURCE_STATE_SHADER_RESOURCE, range});
        command->finish_asset_upload(batch_uploads);
    });
}

void Texture::capture_image_data() {
    PROFILE_SCOPE("Texture::capture_image_data");
    image_data_.clear();
    for (const auto& path : paths_) {
        std::string physical_path = path;
        if (EngineContext::asset()) {
            auto path_opt = EngineContext::asset()->get_physical_path(path);
            if (path_opt) {
                physical_path = path_opt->string();
            }
        }
        
        std::ifstream file(physical_path, std::ios::binary | std::ios::ate);
        if (!file.is_open()) {
            ERR(LogRenderResource, "Failed to open texture for capture: {}", physical_path);
            image_data_.push_back({});
            continue;
        }
        std::streamsize size = file.tellg();
        file.seekg(0, std::ios::beg);
        std::vector<uint8_t> buffer(size);
        if (!file.read(reinterpret_cast<char*>(buffer.data()), size)) {
            ERR(LogRenderResource, "Failed to read texture for capture: {}", physical_path);
            image_data_.push_back({});
            continue;
        }
        image_data_.push_back(std::move(buffer));
    }
}

void Texture::set_data(void* data, uint32_t size) {
    auto backend = EngineContext::rhi();
    if (!backend || !data || !size) return;
    const std::span<const uint8_t> bytes(static_cast<const uint8_t*>(data), size);
    EngineContext::run_device_task([this, backend, bytes] {
        if (!texture_) return;
        auto command = backend->get_immediate_command();
        const TextureSubresourceRange range{TEXTURE_ASPECT_COLOR, 0, mip_levels_, 0, array_layer_};
        command->texture_barrier({texture_, RESOURCE_STATE_UNDEFINED, RESOURCE_STATE_TRANSFER_DST, range});
        if (!command->upload_texture(bytes, texture_, {TEXTURE_ASPECT_COLOR, 0, 0, array_layer_})) {
            ERR(LogRenderResource, "Failed to update texture '{}'", name_);
        }
        command->texture_barrier({texture_, RESOURCE_STATE_TRANSFER_DST, RESOURCE_STATE_SHADER_RESOURCE, range});
        command->submit_pending();
    });
}

#include <cereal/archives/binary.hpp>
#include <cereal/archives/json.hpp>
#include <cereal/types/polymorphic.hpp>

CEREAL_REGISTER_TYPE(Texture);
CEREAL_REGISTER_POLYMORPHIC_RELATION(Asset, Texture);
