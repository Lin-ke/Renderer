#include "platform_rhi.h"
#include "engine/core/utils/profiler.h"
#include <algorithm>
#include <cstring>

DEFINE_LOG_TAG(LogDX12Copy, "DX12Copy");
namespace {
constexpr uint32_t MAX_ASSET_UPLOADS_PER_BATCH = 30;
constexpr uint64_t ASSET_UPLOAD_BATCH_BYTES = 64ull * 1024 * 1024;

DX12Allocation staging_buffer(DX12Backend& backend, uint64_t size, D3D12_HEAP_TYPE type) {
    D3D12_HEAP_PROPERTIES heap = {}; heap.Type = type;
    D3D12_RESOURCE_DESC desc = {};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; desc.Width = size; desc.Height = 1;
    desc.DepthOrArraySize = 1; desc.MipLevels = 1; desc.SampleDesc.Count = 1; desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    return backend.allocate_memory(heap, desc, type == D3D12_HEAP_TYPE_READBACK ?
        D3D12_RESOURCE_STATE_COPY_DEST : D3D12_RESOURCE_STATE_GENERIC_READ,
        type == D3D12_HEAP_TYPE_READBACK ? "Readback" : "Upload");
}
struct Footprints {
    std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> layouts;
    std::vector<UINT> rows;
    std::vector<UINT64> row_sizes;
    UINT64 total = 0;
};
Footprints footprints(DX12Backend& backend, DX12Texture& texture, TextureSubresourceLayers layers) {
    Footprints result;
    uint32_t count = layers.layer_count ? layers.layer_count : texture.get_array_layers() - layers.base_array_layer;
    result.layouts.resize(count); result.rows.resize(count); result.row_sizes.resize(count);
    auto desc = texture.get_resource()->GetDesc();
    for (uint32_t i = 0; i < count; ++i) {
        auto offset = (result.total + 511) & ~511ull;
        UINT64 size = 0;
        backend.get_device()->GetCopyableFootprints(&desc, texture.get_subresource_index(layers.mip_level, layers.base_array_layer + i),
            1, offset, &result.layouts[i], &result.rows[i], &result.row_sizes[i], &size);
        result.total = offset + size;
    }
    return result;
}
}

std::optional<DX12Backend::UploadSlice> DX12Backend::allocate_upload_staging(uint64_t size, uint64_t alignment) {
    if (!size) return std::nullopt;
    std::scoped_lock lock(submission_mutex_);
    // The caller has registered its recording context. Its submission slot owns these slices until the fence completes.
    auto& batch = submissions_[submission_slot_];
    const bool pooled = size <= UPLOAD_PAGE_SIZE;
    if (pooled && !batch.upload_pages.empty()) {
        auto& page = batch.upload_pages.back();
        const auto offset = (page.used_bytes + alignment - 1) & ~(alignment - 1);
        if (offset <= UPLOAD_PAGE_SIZE - size) {
            page.used_bytes = offset + size;
            return UploadSlice{page.resource.Get(), page.mapped + offset, offset};
        }
    }

    UploadPage page;
    if (pooled && !free_upload_pages_.empty()) {
        page = std::move(free_upload_pages_.back());
        free_upload_pages_.pop_back();
    } else {
        PROFILE_SCOPE("DX12UploadPageCreate");
        page.resource = staging_buffer(*this, pooled ? UPLOAD_PAGE_SIZE : size, D3D12_HEAP_TYPE_UPLOAD);
        if (!page.resource) return std::nullopt;
        const D3D12_RANGE read = {0, 0};
        if (FAILED(page.resource->Map(0, &read, reinterpret_cast<void**>(&page.mapped)))) return std::nullopt;
    }

    const UploadSlice slice{page.resource.Get(), page.mapped, 0};
    if (pooled) {
        page.used_bytes = size;
        batch.upload_pages.push_back(std::move(page));
    } else {
        batch.uploads.push_back(std::move(page.resource));
    }
    return slice;
}

RHIBufferRef DX12Backend::allocate_static_geometry(const RHIBufferInfo& info) {
    constexpr uint64_t page_bytes = 16ull * 1024 * 1024;
    const auto stream_type = info.type & (RESOURCE_TYPE_VERTEX_BUFFER | RESOURCE_TYPE_INDEX_BUFFER);
    if ((stream_type != RESOURCE_TYPE_VERTEX_BUFFER && stream_type != RESOURCE_TYPE_INDEX_BUFFER) ||
        (info.type & ~(stream_type | RESOURCE_TYPE_BUFFER)) || !info.stride || info.size % info.stride) {
        return create_buffer(info);
    }

    std::scoped_lock lock(submission_mutex_);
    std::erase_if(geometry_pages_, [](const auto& page) { return page.expired(); });
    for (const auto& entry : geometry_pages_) {
        const auto page = entry.lock();
        if (!page) continue;
        const auto& storage = page->buffer->get_info();
        if (storage.type != (stream_type | RESOURCE_TYPE_BUFFER) || storage.stride != info.stride ||
            info.size > storage.size - page->used_bytes) continue;
        const auto offset = page->used_bytes;
        page->used_bytes += info.size;
        return std::make_shared<DX12Buffer>(info, page, offset);
    }

    auto page_info = info;
    page_info.size = std::max(page_bytes / info.stride * info.stride, info.size);
    page_info.type = stream_type | RESOURCE_TYPE_BUFFER;
    auto buffer = std::make_shared<DX12Buffer>(page_info, shared_from_this());
    if (!buffer->init()) return nullptr;
    auto page = std::make_shared<DX12GeometryPage>(DX12GeometryPage{std::move(buffer), info.size});
    geometry_pages_.push_back(page);
    return std::make_shared<DX12Buffer>(info, std::move(page), 0);
}

RHIBufferRef DX12Backend::create_static_buffer(const RHIBufferInfo& info, const void* data) {
    if (!data || !info.size || !device_) return nullptr;
    auto local_info = info;
    local_info.memory_usage = MEMORY_USAGE_GPU_ONLY;
    local_info.creation_flag = BUFFER_CREATION_NONE;
    auto buffer = allocate_static_geometry(local_info);
    if (!buffer) return nullptr;

    auto* context = get_immediate_context();
    auto* command = context ? context->ensure_recording() : nullptr;
    if (!command) return nullptr;
    const auto upload = allocate_upload_staging(info.size, 1);
    if (!upload) return nullptr;
    std::memcpy(upload->mapped, data, info.size);

    auto* destination = static_cast<DX12Buffer*>(buffer.get());
    destination->transition(command, D3D12_RESOURCE_STATE_COPY_DEST);
    command->CopyBufferRegion(destination->get_resource(), destination->get_buffer_offset(), upload->resource, upload->offset, info.size);
    destination->transition(command, D3D12_RESOURCE_STATE_COMMON);
    context->staging_bytes_ += info.size;
    retain(buffer);
    return buffer;
}

void DX12CommandContext::copy_buffer(RHIBufferRef src, uint64_t src_offset, RHIBufferRef dst, uint64_t dst_offset, uint64_t size) {
    auto backend = backend_.lock(); if (!backend || !src || !dst) return;
    if (src_offset > src->get_info().size || size > src->get_info().size - src_offset || dst_offset > dst->get_info().size || size > dst->get_info().size - dst_offset) return;
    auto* command = ensure_recording(); if (!command) return;
    backend->retain(src); backend->retain(dst);
    auto* source = static_cast<DX12Buffer*>(src.get()); auto* destination = static_cast<DX12Buffer*>(dst.get());
    if (!explicit_barriers_) {
        source->transition(command, D3D12_RESOURCE_STATE_COPY_SOURCE);
        destination->transition(command, D3D12_RESOURCE_STATE_COPY_DEST);
    }
    command->CopyBufferRegion(destination->get_resource(), destination->get_buffer_offset() + dst_offset,
        source->get_resource(), source->get_buffer_offset() + src_offset, size);
}
void DX12CommandContext::copy_buffer_to_texture(RHIBufferRef src, uint64_t offset, RHITextureRef dst, TextureSubresourceLayers layers) {
    auto backend = backend_.lock();
    if (!backend || !src || !dst) return;
    const std::span<const uint8_t> data = static_cast<DX12Buffer*>(src.get())->get_cpu_data();
    if (offset > data.size()) {
        ERR(LogDX12Copy, "Texture upload source offset exceeds the CPU buffer size");
        return;
    }
    if (upload_texture(data.subspan(size_t(offset)), dst, layers)) backend->retain(std::move(src));
}
bool DX12CommandContext::upload_texture(std::span<const uint8_t> data, const RHITextureRef& dst,
    TextureSubresourceLayers layers) {
    auto backend = backend_.lock();
    if (!backend || !dst) return false;
    auto* texture = static_cast<DX12Texture*>(dst.get());
    const uint32_t array_layers = texture->get_array_layers();
    if (!texture->get_resource() || layers.mip_level >= dst->get_info().mip_levels ||
        layers.base_array_layer >= array_layers || layers.layer_count > array_layers - layers.base_array_layer) {
        ERR(LogDX12Copy, "Texture upload destination subresource is out of range");
        return false;
    }

    const auto layout = footprints(*backend, *texture, layers);
    uint64_t required = 0;
    for (size_t i = 0; i < layout.layouts.size(); ++i) {
        required += layout.row_sizes[i] * layout.rows[i] * layout.layouts[i].Footprint.Depth;
    }
    if (required > data.size()) {
        ERR(LogDX12Copy, "Texture upload requires {} packed bytes, received {}", required, data.size());
        return false;
    }

    auto* command = ensure_recording();
    if (!command) return false;
    const auto upload = backend->allocate_upload_staging(layout.total, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
    if (!upload) return false;
    size_t offset = 0;
    for (size_t i = 0; i < layout.layouts.size(); ++i) {
        const auto& placed = layout.layouts[i];
        const uint64_t row_count = uint64_t(placed.Footprint.Depth) * layout.rows[i];
        const auto row_size = size_t(layout.row_sizes[i]);
        auto* dst_row = upload->mapped + placed.Offset;
        for (uint64_t row = 0; row < row_count; ++row) {
            std::memcpy(dst_row + row * placed.Footprint.RowPitch, data.data() + offset, row_size);
            offset += row_size;
        }
    }
    backend->retain(dst);
    if (!explicit_barriers_) {
        texture->transition(command, D3D12_RESOURCE_STATE_COPY_DEST, layers.mip_level, 1,
            layers.base_array_layer, UINT(layout.layouts.size()));
    }
    for (uint32_t i = 0; i < layout.layouts.size(); ++i) {
        D3D12_TEXTURE_COPY_LOCATION source = {};
        source.pResource = upload->resource;
        source.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        source.PlacedFootprint = layout.layouts[i];
        source.PlacedFootprint.Offset += upload->offset;
        D3D12_TEXTURE_COPY_LOCATION destination = {};
        destination.pResource = texture->get_resource();
        destination.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        destination.SubresourceIndex = texture->get_subresource_index(layers.mip_level, layers.base_array_layer + i);
        command->CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);
    }
    dst->record_copy_write();
    staging_bytes_ += layout.total;
    return true;
}
void DX12CommandContext::copy_texture_to_buffer(RHITextureRef src, TextureSubresourceLayers layers, RHIBufferRef dst, uint64_t offset) {
    auto backend = backend_.lock(); if (!backend || !src || !dst || dst->get_info().memory_usage != MEMORY_USAGE_GPU_TO_CPU) return;
    auto* command = ensure_recording(); if (!command) return;
    backend->retain(src); backend->retain(dst);
    auto* texture = static_cast<DX12Texture*>(src.get());
    auto layout = footprints(*backend, *texture, layers);
    uint64_t size = 0;
    for (size_t i = 0; i < layout.layouts.size(); ++i) size += layout.row_sizes[i] * layout.rows[i] * layout.layouts[i].Footprint.Depth;
    if (offset > dst->get_info().size || size > dst->get_info().size - offset) return;
    auto readback = staging_buffer(*backend, layout.total, D3D12_HEAP_TYPE_READBACK); if (!readback) return;
    if (!explicit_barriers_) texture->transition(command, D3D12_RESOURCE_STATE_COPY_SOURCE, layers.mip_level, 1, layers.base_array_layer, UINT(layout.layouts.size()));
    for (uint32_t i = 0; i < layout.layouts.size(); ++i) {
        D3D12_TEXTURE_COPY_LOCATION source = {}; source.pResource = texture->get_resource(); source.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        source.SubresourceIndex = texture->get_subresource_index(layers.mip_level, layers.base_array_layer + i);
        D3D12_TEXTURE_COPY_LOCATION destination = {}; destination.pResource = readback.Get(); destination.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; destination.PlacedFootprint = layout.layouts[i];
        command->CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);
    }
    auto* readback_resource = readback.Get();
    backend->retain_upload(std::move(readback));
    on_complete([readback = readback_resource, dst, layout, offset]() mutable {
        uint8_t* cpu = nullptr; D3D12_RANGE range = {0, SIZE_T(layout.total)};
        if (FAILED(readback->Map(0, &range, reinterpret_cast<void**>(&cpu)))) return;
        auto bytes = dst->snapshot_data(); bytes.resize(size_t(dst->get_info().size));
        for (size_t i = 0; i < layout.layouts.size(); ++i) {
            auto& placed = layout.layouts[i];
            for (uint32_t z = 0; z < placed.Footprint.Depth; ++z) for (uint32_t row = 0; row < layout.rows[i]; ++row) {
                memcpy(bytes.data() + offset, cpu + placed.Offset + (uint64_t(z) * layout.rows[i] + row) * placed.Footprint.RowPitch, size_t(layout.row_sizes[i]));
                offset += layout.row_sizes[i];
            }
        }
        D3D12_RANGE written = {0, 0}; readback->Unmap(0, &written);
        static_cast<DX12Buffer*>(dst.get())->complete_readback(std::move(bytes));
    });
}
void DX12CommandContext::copy_texture(RHITextureRef src, TextureSubresourceLayers source_layers, RHITextureRef dst, TextureSubresourceLayers destination_layers) {
    auto backend = backend_.lock(); if (!backend || !src || !dst) return;
    auto* command = ensure_recording(); if (!command) return;
    backend->retain(src); backend->retain(dst);
    auto* source = static_cast<DX12Texture*>(src.get()); auto* destination = static_cast<DX12Texture*>(dst.get());
    uint32_t count = source_layers.layer_count ? source_layers.layer_count : source->get_array_layers() - source_layers.base_array_layer;
    if (!explicit_barriers_) {
        source->transition(command, D3D12_RESOURCE_STATE_COPY_SOURCE, source_layers.mip_level, 1, source_layers.base_array_layer, count);
        destination->transition(command, D3D12_RESOURCE_STATE_COPY_DEST, destination_layers.mip_level, 1, destination_layers.base_array_layer, count);
    }
    for (uint32_t i = 0; i < count; ++i) {
        D3D12_TEXTURE_COPY_LOCATION from = {}; from.pResource = source->get_resource(); from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        from.SubresourceIndex = source->get_subresource_index(source_layers.mip_level, source_layers.base_array_layer + i);
        D3D12_TEXTURE_COPY_LOCATION to = {}; to.pResource = destination->get_resource(); to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        to.SubresourceIndex = destination->get_subresource_index(destination_layers.mip_level, destination_layers.base_array_layer + i);
        command->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    }
    if (count) dst->record_copy_write();
}
bool DX12CommandContext::read_texture(RHITextureRef texture, void* data, uint32_t size) {
    auto backend = backend_.lock(); if (!backend || !texture || !data) return false;
    auto info = texture->get_info(); uint64_t bytes = uint64_t(info.extent.width) * info.extent.height * DX12Backend::get_format_byte_size(info.format);
    if (!bytes || size < bytes) return false;
    auto buffer = backend->create_buffer({.size = bytes, .memory_usage = MEMORY_USAGE_GPU_TO_CPU}); if (!buffer) return false;
    auto* command = ensure_recording(); if (!command) return false;
    auto* native = static_cast<DX12Texture*>(texture.get()); auto old = native->get_subresource_state(0);
    copy_texture_to_buffer(texture, {TEXTURE_ASPECT_COLOR, 0, 0, 1}, buffer, 0);
    native->transition(command, old, 0, 1, 0, 1);
    backend->submit_and_wait(this);
    auto result = buffer->snapshot_data(); if (result.size() < bytes) return false;
    memcpy(data, result.data(), size_t(bytes)); return true;
}

DX12CommandContextImmediate::DX12CommandContextImmediate(DX12Backend& backend) : backend_(backend) {}
DX12CommandContext* DX12CommandContextImmediate::ensure_context() {
    if (!cmd_context_ || (!cmd_context_->is_recording() && !backend_.is_fence_complete(cmd_context_->submission_fence()))) {
        auto free = std::find_if(contexts_.begin(), contexts_.end(), [&](const auto& context) {
            return backend_.is_fence_complete(context->submission_fence());
        });
        if (free != contexts_.end()) {
            cmd_context_ = *free;
        } else {
            auto context = std::make_shared<DX12CommandContext>(nullptr, backend_.shared_from_this());
            if (!context->init()) return nullptr;
            contexts_.push_back(context);
            cmd_context_ = std::move(context);
        }
    }
    cmd_context_->ensure_recording();
    return cmd_context_.get();
}
void DX12CommandContextImmediate::flush() { backend_.submit_and_wait(cmd_context_.get()); }
void DX12CommandContextImmediate::submit_pending() {
    if (cmd_context_ && cmd_context_->is_recording()) {
        PROFILE_SCOPE("DX12ImmediateSubmit");
        backend_.submit(cmd_context_.get());
    }
}
void DX12CommandContextImmediate::finish_asset_upload(bool batch_uploads) {
    if (!cmd_context_ || !cmd_context_->is_recording()) return;
    if (!batch_uploads || ++cmd_context_->asset_upload_count_ >= MAX_ASSET_UPLOADS_PER_BATCH ||
        cmd_context_->staging_bytes_ >= ASSET_UPLOAD_BATCH_BYTES) {
        submit_pending();
    }
}
void DX12CommandContextImmediate::texture_barrier(const RHITextureBarrier& b) { ensure_context()->texture_barrier(b); }
void DX12CommandContextImmediate::buffer_barrier(const RHIBufferBarrier& b) { ensure_context()->buffer_barrier(b); }
void DX12CommandContextImmediate::copy_texture_to_buffer(RHITextureRef src, TextureSubresourceLayers layers, RHIBufferRef dst, uint64_t offset) { ensure_context()->copy_texture_to_buffer(src, layers, dst, offset); }
void DX12CommandContextImmediate::copy_buffer_to_texture(RHIBufferRef src, uint64_t offset, RHITextureRef dst, TextureSubresourceLayers layers) { ensure_context()->copy_buffer_to_texture(src, offset, dst, layers); }
bool DX12CommandContextImmediate::upload_texture(std::span<const uint8_t> data, RHITextureRef dst, TextureSubresourceLayers layers) {
    auto* context = ensure_context();
    return context && context->upload_texture(data, dst, layers);
}
void DX12CommandContextImmediate::copy_buffer(RHIBufferRef src, uint64_t soff, RHIBufferRef dst, uint64_t doff, uint64_t size) { ensure_context()->copy_buffer(src, soff, dst, doff, size); }
void DX12CommandContextImmediate::copy_texture(RHITextureRef src, TextureSubresourceLayers sl, RHITextureRef dst, TextureSubresourceLayers dl) { ensure_context()->copy_texture(src, sl, dst, dl); }
void DX12CommandContextImmediate::generate_mips(RHITextureRef texture) { ensure_context()->generate_mips(texture); }
RHICommandContextImmediateRef DX12Backend::get_immediate_command() {
    if (!immediate_command_) immediate_command_ = std::make_shared<DX12CommandContextImmediate>(*this);
    return immediate_command_;
}

namespace {
void execute_indirect(DX12CommandContext& context, DX12Backend& backend, const RHIIndirectDrawInfo& info,
    D3D12_INDIRECT_ARGUMENT_TYPE type, uint32_t command_size) {
    if (!info.max_draw_count) return;
    const auto stride = info.stride ? info.stride : command_size;
    if (!info.arguments || info.offset % 4 || stride % 4 || stride < command_size ||
        info.offset > info.arguments->get_info().size ||
        uint64_t(info.max_draw_count) * stride > info.arguments->get_info().size - info.offset ||
        (info.count_buffer && (info.count_offset % 4 || info.count_offset > info.count_buffer->get_info().size ||
            sizeof(uint32_t) > info.count_buffer->get_info().size - info.count_offset))) {
        ERR(LogDX12Copy, "Invalid indirect argument range, stride or counter");
        return;
    }
    auto* command = context.ensure_recording(); if (!command) return;
    auto* signature = backend.indirect_signature(type, stride); if (!signature) return;
    auto* native = static_cast<DX12Buffer*>(info.arguments.get());
    if (!context.uses_explicit_barriers()) native->transition(command, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
    backend.retain(info.arguments);
    ID3D12Resource* counter = nullptr;
    if (info.count_buffer) {
        auto* buffer = static_cast<DX12Buffer*>(info.count_buffer.get());
        if (!context.uses_explicit_barriers()) buffer->transition(command, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
        backend.retain(info.count_buffer);
        counter = buffer->get_resource();
    }
    command->ExecuteIndirect(signature, info.max_draw_count, native->get_resource(), info.offset, counter, info.count_offset);
}
}
ID3D12CommandSignature* DX12Backend::indirect_signature(D3D12_INDIRECT_ARGUMENT_TYPE type, uint32_t stride) {
    std::scoped_lock lock(submission_mutex_);
    auto& signature = indirect_signatures_[{type, stride}];
    if (!signature) {
        D3D12_INDIRECT_ARGUMENT_DESC argument{}; argument.Type = type;
        D3D12_COMMAND_SIGNATURE_DESC description{};
        description.ByteStride = stride; description.NumArgumentDescs = 1; description.pArgumentDescs = &argument;
        if (FAILED(device_->CreateCommandSignature(&description, nullptr, IID_PPV_ARGS(&signature))))
            ERR(LogDX12Copy, "Failed to create indirect command signature");
    }
    return signature.Get();
}
void DX12CommandContext::draw_indirect(RHIBufferRef buffer, uint32_t offset, uint32_t count) {
    draw_indirect({.arguments = buffer, .offset = offset, .max_draw_count = count});
}
void DX12CommandContext::draw_indexed_indirect(RHIBufferRef buffer, uint32_t offset, uint32_t count) {
    draw_indexed_indirect({.arguments = buffer, .offset = offset, .max_draw_count = count});
}
void DX12CommandContext::draw_indirect(const RHIIndirectDrawInfo& info) {
    auto backend = backend_.lock(); if (!backend || !current_graphics_pipeline_ || !flush_graphics_bindings()) return;
    execute_indirect(*this, *backend, info, D3D12_INDIRECT_ARGUMENT_TYPE_DRAW, sizeof(RHIIndirectCommand));
}
void DX12CommandContext::draw_indexed_indirect(const RHIIndirectDrawInfo& info) {
    auto backend = backend_.lock(); if (!backend || !current_graphics_pipeline_ || !flush_graphics_bindings()) return;
    execute_indirect(*this, *backend, info, D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED, sizeof(RHIIndexedIndirectCommand));
}
void DX12CommandContext::dispatch_indirect(RHIBufferRef buffer, uint32_t offset) {
    auto backend = backend_.lock(); if (!backend || !current_compute_pipeline_ || !flush_compute_bindings()) return;
    execute_indirect(*this, *backend, {.arguments = buffer, .offset = offset, .max_draw_count = 1}, D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH, 12);
}
