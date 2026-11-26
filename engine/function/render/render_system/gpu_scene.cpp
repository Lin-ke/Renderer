#include "gpu_scene.h"
#include "engine/function/render/render_pass/draw_material.h"
#include "engine/main/engine_context.h"
#include "render_system.h"
#include "engine/core/utils/profiler.h"
#include <algorithm>
#include <cstring>
#include <limits>
#include <unordered_map>

DEFINE_LOG_TAG(LogGpuScene, "GpuScene");

namespace render {

std::shared_ptr<GpuSceneFrame> GpuSceneFrame::create(const std::vector<DrawBatch>& instances, const Mat4& view_projection,
    RHIDescriptorSetRef indexed_textures) {
    PROFILE_FUNCTION();
    // One-dimensional SM5 dispatch, with 64 candidates per group.
    if (instances.size() > 65535u * 64u) {
        ERR(LogGpuScene, "GPU Driven candidate count exceeds the single-dispatch capacity");
        return nullptr;
    }
    auto frame = std::make_shared<GpuSceneFrame>();
    frame->indexed_textures_ = std::move(indexed_textures);
    frame->instances_ = instances;
    frame->view_.view_projection = view_projection;
    frame->view_.instance_count = static_cast<uint32_t>(instances.size());
    std::unordered_map<const DrawMaterial*, uint32_t> material_indices;
    for (const auto& instance : instances) {
        if (!instance.vertex_buffer || !instance.index_buffer) return nullptr;
        const auto& positions = instance.vertex_buffer->get_info();
        const auto& indices = instance.index_buffer->get_info();
        if (positions.memory_usage != MEMORY_USAGE_GPU_ONLY || indices.memory_usage != MEMORY_USAGE_GPU_ONLY ||
            positions.stride != sizeof(Vec3) || indices.stride != sizeof(uint32_t) ||
            positions.size % sizeof(Vec3) || !positions.size || indices.size % sizeof(uint32_t) ||
            uint64_t(instance.index_offset) + instance.index_count > indices.size / sizeof(uint32_t)) {
            ERR(LogGpuScene, "GPU Driven solid rendering requires immutable float3 positions and uint32 indices");
            return nullptr;
        }
        auto backing = [](const RHIBufferRef& buffer) {
            auto page = buffer->get_backing_buffer();
            return page ? page : buffer;
        };
        DrawGroup candidate;
        candidate.attributes[0] = backing(instance.vertex_buffer);
        candidate.indices = backing(instance.index_buffer);
        if (candidate.attributes[0]->get_info().size > UINT32_MAX || candidate.indices->get_info().size > UINT32_MAX)
            return nullptr;
        if (frame->indexed_textures_) {
            const auto& material = instance.material_snapshot;
            if (!material || !material->pbr || !(material->pass_mask & PASS_MASK_DEFERRED_PASS) ||
                (material->pass_mask & PASS_MASK_NPR_FORWARD)) return nullptr;
            candidate.cull_mode = material->cull_mode < CULL_MODE_MAX_ENUM ? material->cull_mode : CULL_MODE_BACK;
            const bool alpha_mask = material->pbr->alpha_clip > 0.0f && material->pbr->use_albedo_map > 0.5f;
            candidate.writes_prepass = material->use_for_depth_pass && !alpha_mask;
            const std::array attributes{instance.normal_buffer, instance.texcoord_buffer, instance.tangent_buffer};
            constexpr std::array strides{sizeof(Vec3), sizeof(Vec2), sizeof(Vec4)};
            for (size_t i = 0; i < attributes.size(); ++i) {
                const auto& buffer = attributes[i];
                if (!buffer || buffer->get_info().memory_usage != MEMORY_USAGE_GPU_ONLY ||
                    buffer->get_info().stride != strides[i] || buffer->get_buffer_offset() % strides[i] ||
                    buffer->get_info().size / strides[i] < positions.size / sizeof(Vec3)) return nullptr;
                candidate.attributes[i + 1] = backing(buffer);
                if (candidate.attributes[i + 1]->get_info().size > UINT32_MAX) return nullptr;
            }
            const auto [entry, inserted] = material_indices.try_emplace(material.get(), uint32_t(frame->materials_.size()));
            if (inserted) frame->materials_.push_back(material);
            frame->material_indices_.push_back(entry->second);
        }
        auto found = std::find_if(frame->groups_.begin(), frame->groups_.end(), [&](const auto& group) {
            return group.attributes == candidate.attributes && group.indices == candidate.indices &&
                group.cull_mode == candidate.cull_mode && group.writes_prepass == candidate.writes_prepass;
        });
        const auto group_index = static_cast<uint32_t>(found - frame->groups_.begin());
        if (found == frame->groups_.end()) {
            frame->groups_.push_back(std::move(candidate));
        }
        frame->instance_groups_.push_back(group_index);
        ++frame->groups_[group_index].capacity;
    }
    uint32_t first_draw = 0;
    for (auto& group : frame->groups_) {
        group.first_draw = first_draw;
        first_draw += group.capacity;
    }
    frame->view_.group_count = static_cast<uint32_t>(frame->groups_.size());
    frame->instance_info_ = {.size = uint64_t(std::max(1u, frame->instance_count())) * sizeof(GpuSceneInstance),
        .stride = sizeof(GpuSceneInstance), .memory_usage = MEMORY_USAGE_GPU_ONLY, .type = RESOURCE_TYPE_BUFFER};
    frame->upload_info_ = {.size = frame->instance_info_.size, .memory_usage = MEMORY_USAGE_CPU_TO_GPU, .type = RESOURCE_TYPE_BUFFER};
    frame->view_info_ = {.size = sizeof(GpuSceneView), .memory_usage = MEMORY_USAGE_CPU_TO_GPU, .type = RESOURCE_TYPE_UNIFORM_BUFFER};
    if (frame->indexed_textures_) {
        frame->material_info_ = {.size = std::max(size_t{1}, frame->materials_.size()) * sizeof(GpuSceneMaterial),
            .stride = sizeof(GpuSceneMaterial), .memory_usage = MEMORY_USAGE_CPU_TO_GPU, .type = RESOURCE_TYPE_BUFFER};
    }
    return frame;
}

bool GpuScene::prepare(GpuSceneFrame& frame, uint32_t frame_slot) {
    PROFILE_FUNCTION();
    auto backend = EngineContext::rhi();
    if (!backend || frame.prepared_) return false;
    auto& resources = frames_[frame_slot % frames_.size()];
    auto ensure = [&](RHIBufferRef& buffer, const RHIBufferInfo& info) {
        if (!buffer || buffer->get_info().size < info.size) buffer = backend->create_buffer(info);
        return bool(buffer);
    };
    if (!ensure(resources.upload, frame.upload_info_) || !ensure(resources.instances, frame.instance_info_) ||
        !ensure(resources.view, frame.view_info_)) return false;
    if (frame.indexed_textures_) {
        if (!ensure(resources.materials, frame.material_info_)) return false;
        frame.material_buffer_ = resources.materials;
        if (!prepare_materials(frame)) return false;
    }
    std::vector<GpuSceneInstance> data(std::max(1u, frame.instance_count()));
    for (size_t i = 0; i < frame.instances_.size(); ++i) {
        const auto& input = frame.instances_[i]; auto& output = data[i];
        output.model = input.model_matrix;
        output.bounds_min = Vec4(input.bounds.min.x, input.bounds.min.y, input.bounds.min.z, 0);
        output.bounds_max = Vec4(input.bounds.max.x, input.bounds.max.y, input.bounds.max.z, 0);
        output.color = input.material_snapshot && input.material_snapshot->pbr ?
            input.material_snapshot->pbr->albedo : Vec4(1,1,1,1);
        if (frame.debug_colors_) {
            uint32_t hash = input.object_id * 0x9e3779b9u;
            hash ^= hash >> 16;
            const auto channel = [&](uint32_t shift) { return 0.2f + 0.8f * float((hash >> shift) & 255u) / 255.0f; };
            output.color = Vec4(channel(0),channel(8),channel(16),1);
        }
        output.index_count = input.index_count;
        output.first_index = static_cast<uint32_t>(input.index_buffer->get_buffer_offset() / sizeof(uint32_t)) + input.index_offset;
        output.vertex_offset = static_cast<uint32_t>(input.vertex_buffer->get_buffer_offset() / sizeof(Vec3));
        output.draw_group = frame.instance_groups_[i];
        output.first_draw = frame.groups_[output.draw_group].first_draw;
        if (frame.indexed_textures_) {
            output.normal_offset = static_cast<uint32_t>(input.normal_buffer->get_buffer_offset() / sizeof(Vec3));
            output.texcoord_offset = static_cast<uint32_t>(input.texcoord_buffer->get_buffer_offset() / sizeof(Vec2));
            output.tangent_offset = static_cast<uint32_t>(input.tangent_buffer->get_buffer_offset() / sizeof(Vec4));
            output.inv_model = input.inv_model_matrix;
            output.material_index = frame.material_indices_[i];
        }
    }
    auto* mapped = resources.upload->map(); if (!mapped) return false;
    memcpy(mapped, data.data(), size_t(frame.instance_info_.size));
    resources.upload->unmap_written_range(0, frame.instance_info_.size);
    mapped = resources.view->map(); if (!mapped) return false;
    memcpy(mapped, &frame.view_, sizeof(frame.view_)); resources.view->unmap();
    frame.upload_buffer_ = resources.upload; frame.instances_buffer_ = resources.instances;
    frame.view_buffer_ = resources.view;
    frame.prepared_ = true;
    return true;
}

bool GpuSceneFrame::bind(RDGBuilder& graph) const {
    return prepared_ && graph.bind_external_buffer(instances_handle_, instances_buffer_) &&
        graph.bind_external_buffer(upload_handle_, upload_buffer_) && graph.bind_external_buffer(view_handle_, view_buffer_) &&
        (!indexed_textures_ || graph.bind_external_buffer(material_handle_, material_buffer_));
}

bool GpuScene::prepare_materials(GpuSceneFrame& frame) {
    PROFILE_FUNCTION();
    return upload_gpu_materials(frame.materials_, frame.indexed_textures_, frame.material_buffer_);
}

bool upload_gpu_materials(std::span<const std::shared_ptr<const DrawMaterial>> materials,
    const RHIDescriptorSetRef& indexed_textures, const RHIBufferRef& buffer) {
    auto backend = EngineContext::rhi();
    auto* render_system = EngineContext::render_system();
    const auto fallbacks = GBufferPass::fallback_textures(*render_system);
    std::unordered_map<const RHITexture*, uint32_t> texture_indices;
    std::vector<GpuSceneMaterial> data(materials.size());
    for (size_t i = 0; i < materials.size(); ++i) {
        const auto& material = *materials[i];
        auto& output = data[i];
        output.parameters = *material.pbr;
        for (uint32_t slot = 0; slot < material.textures.size(); ++slot) {
            const auto& texture = material.textures[slot] ? material.textures[slot] : fallbacks[slot];
            const auto [entry, inserted] = texture_indices.try_emplace(texture.get(), 0);
            if (inserted) {
                auto view = backend->create_texture_view({.texture = texture, .view_type = VIEW_TYPE_2D,
                    .subresource = {.aspect = TEXTURE_ASPECT_COLOR}});
                const auto index = indexed_textures->index_texture(view);
                if (!index) return false;
                entry->second = *index;
            }
            output.texture_indices[slot] = entry->second;
        }
    }
    auto* mapped = buffer->map();
    if (!mapped) return false;
    const auto size = data.size() * sizeof(GpuSceneMaterial);
    memcpy(mapped, data.data(), size);
    buffer->unmap_written_range(0, size);
    return true;
}

void GpuSceneFrame::record_uploads(RDGPassContext context) const {
    context.command->copy_buffer(upload_buffer_, 0, instances_buffer_, 0, instance_info_.size);
}

}
