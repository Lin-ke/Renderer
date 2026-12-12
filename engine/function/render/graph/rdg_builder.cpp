#include "engine/function/render/graph/rdg_builder.h"

#include "engine/core/dependency_graph/dependency_graph.h"
#include "engine/core/log/Log.h"
#include "engine/main/engine_context.h"
#include "engine/function/render/graph/rdg_edge.h"
#include "engine/function/render/graph/rdg_handle.h"
#include "engine/function/render/graph/rdg_node.h"
#include "engine/function/render/rhi/rhi_structs.h"
#include "engine/function/render/rhi/rhi_resource.h"

#include "engine/core/utils/profiler.h"
#include <algorithm>
#include <array>
#include <cstdint>
#include <string>
#include <vector>
#include <format>
#include <fstream>

DEFINE_LOG_TAG(LogRDGBuilder, "RDGBuilder");

RDGPassNodeRef RDGBlackBoard::pass(std::string name) {
    auto found = passes_.find(name);
    if (found != passes_.end()) {
        return found->second;
    }
    return nullptr;
}

RDGBufferNodeRef RDGBlackBoard::buffer(std::string name) {
    auto found = buffers_.find(name);
    if (found != buffers_.end()) {
        return found->second;
    }
    return nullptr;
}

RDGTextureNodeRef RDGBlackBoard::texture(std::string name) {
    auto found = textures_.find(name);
    if (found != textures_.end()) {
        return found->second;
    }
    return nullptr;
}

void RDGBlackBoard::add_pass(RDGPassNodeRef pass) {
    passes_[pass->name()] = pass;
}

void RDGBlackBoard::add_buffer(RDGBufferNodeRef buffer) {
    buffers_[buffer->name()] = buffer;
}

void RDGBlackBoard::add_texture(RDGTextureNodeRef texture) {
    textures_[texture->name()] = texture;
}

RDGTextureBuilder RDGBuilder::create_texture(std::string name) {
    RDGTextureNodeRef texture_node = graph_->CreateNode<RDGTextureNode>(name);
    black_board_.add_texture(texture_node);
    return RDGTextureBuilder(this, texture_node);
}

RDGBufferBuilder RDGBuilder::create_buffer(std::string name) {
    RDGBufferNodeRef buffer_node = graph_->CreateNode<RDGBufferNode>(name);
    black_board_.add_buffer(buffer_node);
    return RDGBufferBuilder(this, buffer_node);
}

RDGRenderPassBuilder RDGBuilder::create_render_pass(std::string name) {
    RDGRenderPassNodeRef pass_node = graph_->CreateNode<RDGRenderPassNode>(name);
    black_board_.add_pass(pass_node);
    passes_.push_back(pass_node);
    return RDGRenderPassBuilder(this, pass_node);
}

RDGComputePassBuilder RDGBuilder::create_compute_pass(std::string name) {
    RDGComputePassNodeRef pass_node = graph_->CreateNode<RDGComputePassNode>(name);
    black_board_.add_pass(pass_node);
    passes_.push_back(pass_node);
    return RDGComputePassBuilder(this, pass_node);
}

RDGRayTracingPassBuilder RDGBuilder::create_ray_tracing_pass(std::string name) {
    RDGRayTracingPassNodeRef pass_node = graph_->CreateNode<RDGRayTracingPassNode>(name);
    black_board_.add_pass(pass_node);
    passes_.push_back(pass_node);
    return RDGRayTracingPassBuilder(this, pass_node);
}

RDGPresentPassBuilder RDGBuilder::create_present_pass(std::string name) {
    RDGPresentPassNodeRef pass_node = graph_->CreateNode<RDGPresentPassNode>(name);
    black_board_.add_pass(pass_node);
    passes_.push_back(pass_node);
    return RDGPresentPassBuilder(this, pass_node);
}

RDGCopyPassBuilder RDGBuilder::create_copy_pass(std::string name) {
    RDGCopyPassNodeRef pass_node = graph_->CreateNode<RDGCopyPassNode>(name);
    black_board_.add_pass(pass_node);
    passes_.push_back(pass_node);
    return RDGCopyPassBuilder(this, pass_node);
}

RDGTextureHandle RDGBuilder::get_texture(std::string name) {
    auto node = black_board_.texture(name);
    if (node == nullptr) {
        WARN(LogRDGBuilder, "Unable to find RDG resource [{}], please check name!", name.c_str());
        return RDGTextureHandle(UINT32_MAX);
    }
    return node->get_handle();
}

RDGBufferHandle RDGBuilder::get_buffer(std::string name) {
    auto node = black_board_.buffer(name);
    if (node == nullptr) {
        WARN(LogRDGBuilder, "Unable to find RDG resource [{}], please check name!", name.c_str());
        return RDGBufferHandle(UINT32_MAX);
    }
    return node->get_handle();
}

bool RDGBuilder::execute(const RHICommandListRef& command) {
    return compile() && execute_compiled(command, EngineContext::current_frame_index());
}

bool RDGBuilder::execute_compiled(RHICommandListRef command, uint32_t frame_slot) {
    return prepare_pipeline(frame_slot, [&](uint32_t) { return command; }, false);
}

bool RDGBuilder::has_async_compute() const {
    return std::ranges::any_of(execution_passes_, [](const auto* pass) { return pass->uses_async_compute(); });
}

bool RDGBuilder::set_texture_final_state(RDGTextureHandle handle, RHIResourceState state) {
    auto* node = dynamic_cast<RDGTextureNode*>(graph_->GetNode(handle.id()));
    if (!node || (!node->is_imported() && !node->is_exported_)) return false;
    final_texture_states_[handle.id()] = state;
    return true;
}

std::optional<RHITextureInfo> RDGBuilder::declare_external_texture(RDGTextureHandle handle, RHIResourceState initial_state) {
    auto* node = dynamic_cast<RDGTextureNode*>(graph_->GetNode(handle.id()));
    if (compiled_ || !node || node->is_imported() || node->is_exported_ || node->imported_texture_) return std::nullopt;
    if (node->info_.mip_levels == 0) node->info_.mip_levels = node->info_.extent.mip_size();
    node->is_imported_ = true;
    node->init_state_ = initial_state;
    return node->info_;
}

bool RDGBuilder::prepare_pipeline(uint32_t frame_slot, const std::function<RHICommandListRef(uint32_t)>& command_for_pass,
    bool validate_access, const std::function<RHICommandListRef(uint32_t, bool)>& command_for_barrier) {
    RDGExecution execution(*this, frame_slot);
    return execution.prepare_pipeline(command_for_pass, validate_access, command_for_barrier);
}

void RDGBuilder::reset_executed_graph() {
    extracted_textures_.clear(); extracted_buffers_.clear(); final_texture_states_.clear();
    execution_passes_.clear(); resource_keys_.clear(); resource_lifetimes_.clear(); texture_usages_.clear(); buffer_usages_.clear();
    passes_.clear();
    compiled_dependencies_.clear();
    graph_ = std::make_shared<DependencyGraph::DependencyGraph>();
    black_board_.clear();
    compiled_ = false;
}
Extent3D RDGBuilder::get_texture_extent(RDGTextureHandle handle) const {
    auto* texture = dynamic_cast<RDGTextureNode*>(graph_->GetNode(handle.id()));
    return texture ? texture->get_info().extent : Extent3D{};
}

RHIFormat RDGBuilder::get_texture_format(RDGTextureHandle handle) const {
    auto* node = dynamic_cast<RDGTextureNode*>(graph_->GetNode(handle.id()));
    return node ? node->get_info().format : FORMAT_UKNOWN;
}

RDGTextureBuilder& RDGTextureBuilder::import(RHITextureRef texture, RHIResourceState init_state) {
    import(texture->get_info(), init_state);
    this->texture_->imported_texture_ = texture;
    return *this;
}

RDGTextureBuilder& RDGTextureBuilder::import(const RHITextureInfo& info, RHIResourceState init_state) {
    texture_->is_imported_ = true;
    texture_->info_ = info;
    texture_->init_state_ = init_state;
    return *this;
}

RDGTextureBuilder& RDGTextureBuilder::extent(Extent3D extent) {
    texture_->info_.extent = extent;
    return *this;
}

RDGTextureBuilder& RDGTextureBuilder::format(RHIFormat format) {
    texture_->info_.format = format;
    return *this;
}

RDGTextureBuilder& RDGTextureBuilder::memory_usage(enum MemoryUsage memory_usage) {
    texture_->info_.memory_usage = memory_usage;
    return *this;
}

RDGTextureBuilder& RDGTextureBuilder::allow_read_write() {
    texture_->info_.type |= RESOURCE_TYPE_RW_TEXTURE;
    return *this;
}

RDGTextureBuilder& RDGTextureBuilder::allow_render_target() {
    texture_->info_.type |= RESOURCE_TYPE_RENDER_TARGET;
    return *this;
}

RDGTextureBuilder& RDGTextureBuilder::allow_depth_stencil() {
    texture_->info_.type |= RESOURCE_TYPE_DEPTH_STENCIL;
    return *this;
}

RDGTextureBuilder& RDGTextureBuilder::mip_levels(uint32_t mip_levels) {
    texture_->info_.mip_levels = mip_levels;
    return *this;
}

RDGTextureBuilder& RDGTextureBuilder::array_layers(uint32_t array_layers) {
    texture_->info_.array_layers = array_layers;
    return *this;
}

RDGBufferBuilder& RDGBufferBuilder::import(RHIBufferRef buffer, RHIResourceState init_state) {
    this->buffer_->is_imported_ = true;
    this->buffer_->imported_buffer_ = buffer;
    this->buffer_->info_ = buffer->get_info();
    this->buffer_->init_state_ = init_state;
    return *this;
}

RDGBufferBuilder& RDGBufferBuilder::import(const RHIBufferInfo& info, RHIResourceState init_state) {
    buffer_->is_imported_ = true; buffer_->info_ = info; buffer_->init_state_ = init_state;
    return *this;
}

RDGBufferBuilder& RDGBufferBuilder::size(uint64_t size) {
    buffer_->info_.size = size;
    return *this;
}

RDGBufferBuilder& RDGBufferBuilder::stride(uint32_t stride) {
    buffer_->info_.stride = stride;
    return *this;
}

RDGBufferBuilder& RDGBufferBuilder::allow_indirect() {
    buffer_->info_.type |= RESOURCE_TYPE_INDIRECT_BUFFER;
    return *this;
}

RDGBufferBuilder& RDGBufferBuilder::memory_usage(enum MemoryUsage memory_usage) {
    buffer_->info_.memory_usage = memory_usage;
    return *this;
}

RDGBufferBuilder& RDGBufferBuilder::allow_vertex_buffer() {
    buffer_->info_.type |= RESOURCE_TYPE_VERTEX_BUFFER;
    return *this;
}

RDGBufferBuilder& RDGBufferBuilder::allow_index_buffer() {
    buffer_->info_.type |= RESOURCE_TYPE_INDEX_BUFFER;
    return *this;
}

RDGBufferBuilder& RDGBufferBuilder::allow_read_write() {
    buffer_->info_.type |= RESOURCE_TYPE_RW_BUFFER;
    return *this;
}

RDGBufferBuilder& RDGBufferBuilder::allow_read() {
    buffer_->info_.type |= RESOURCE_TYPE_UNIFORM_BUFFER;
    return *this;
}

namespace {
void add_buffer_access(const std::shared_ptr<DependencyGraph::DependencyGraph>& graph, RDGPassNode* pass,
    RDGBufferHandle buffer, RHIResourceState state, bool write, uint32_t offset, uint32_t size) {
    auto* edge = graph->CreateEdge<RDGBufferEdge>();
    edge->state = state; edge->offset = offset; edge->size = size;
    edge->as_buffer_read = !write; edge->as_buffer_write = write;
    if (write) graph->Link(pass, graph->GetNode(buffer.id()), edge);
    else graph->Link(graph->GetNode(buffer.id()), pass, edge);
}
}

RDGRenderPassBuilder& RDGRenderPassBuilder::indirect_read(RDGBufferHandle buffer, uint32_t offset, uint32_t size) {
    add_buffer_access(graph_, pass_, buffer, RESOURCE_STATE_INDIRECT_ARGUMENT, false, offset, size);
    return *this;
}
RDGRenderPassBuilder& RDGRenderPassBuilder::vertex_read(RDGBufferHandle buffer, uint32_t offset, uint32_t size) {
    add_buffer_access(graph_, pass_, buffer, RESOURCE_STATE_VERTEX_BUFFER, false, offset, size);
    return *this;
}
RDGRenderPassBuilder& RDGRenderPassBuilder::index_read(RDGBufferHandle buffer, uint32_t offset, uint32_t size) {
    add_buffer_access(graph_, pass_, buffer, RESOURCE_STATE_INDEX_BUFFER, false, offset, size);
    return *this;
}
RDGRenderPassBuilder& RDGRenderPassBuilder::vertex_read(const RHIBufferRef& buffer) {
    if (buffer) vertex_read(builder_->create_buffer("ExternalVertex").import(buffer, RESOURCE_STATE_COMMON).finish());
    return *this;
}
RDGRenderPassBuilder& RDGRenderPassBuilder::index_read(const RHIBufferRef& buffer) {
    if (buffer) index_read(builder_->create_buffer("ExternalIndex").import(buffer, RESOURCE_STATE_COMMON).finish());
    return *this;
}
RDGRenderPassBuilder& RDGRenderPassBuilder::sample(RDGTextureHandle texture, TextureSubresourceRange range) {
    declare_sample(static_cast<RDGTextureNodeRef>(graph_->GetNode(texture.id())), {}, range);
    return *this;
}
RDGRenderPassBuilder& RDGRenderPassBuilder::sample(const RHITextureRef& texture) {
    if (texture) declare_sample(nullptr, texture, {});
    return *this;
}

RDGSampledViewHandle RDGRenderPassBuilder::sample_view(RDGTextureHandle texture, TextureSubresourceRange range) {
    return request_sampled_view(declare_sample(static_cast<RDGTextureNodeRef>(graph_->GetNode(texture.id())), {}, range));
}

RDGSampledViewHandle RDGRenderPassBuilder::sample_view(const RHITextureRef& texture, TextureSubresourceRange range) {
    return texture ? request_sampled_view(declare_sample(nullptr, texture, range)) : RDGSampledViewHandle{};
}

RDGRenderPassNode::SampledRead& RDGRenderPassBuilder::declare_sample(RDGTextureNodeRef node,
    const RHITextureRef& texture, TextureSubresourceRange range) {
    const auto& info = node ? node->get_info() : texture->get_info();
    const auto mips = info.mip_levels ? info.mip_levels : info.extent.mip_size();
    if (!range.aspect) {
        range.aspect = is_depth_stencil_format(info.format) ? TEXTURE_ASPECT_DEPTH_STENCIL :
            is_depth_format(info.format) ? TEXTURE_ASPECT_DEPTH : TEXTURE_ASPECT_COLOR;
    }
    if (!range.level_count && range.base_mip_level < mips)
        range.level_count = mips - range.base_mip_level;
    if (!range.layer_count && range.base_array_layer < info.array_layers)
        range.layer_count = info.array_layers - range.base_array_layer;

    const auto* resource = node ? node->get_imported_texture().get() : texture.get();
    using SampledTexture = RDGRenderPassNode::SampledTexture;
    const auto key = resource ? SampledTexture{resource} : SampledTexture{node};
    const auto [begin, end] = pass_->sampled_reads_.equal_range(key);
    for (auto it = begin; it != end; ++it) {
        if (it->second.edge->subresource == range) return it->second;
    }

    if (!node) {
        if (begin != end) {
            node = begin->second.edge->From<RDGTextureNode>();
        } else {
            auto handle = builder_->create_texture("ExternalSample").import(texture, RESOURCE_STATE_SHADER_RESOURCE).finish();
            node = static_cast<RDGTextureNodeRef>(graph_->GetNode(handle.id()));
        }
    }
    auto* edge = graph_->CreateEdge<RDGTextureEdge>();
    edge->state = RESOURCE_STATE_SHADER_RESOURCE;
    edge->subresource = range;
    graph_->Link(node, pass_, edge);
    return pass_->sampled_reads_.emplace(key, RDGRenderPassNode::SampledRead{edge, {}})->second;
}

RDGSampledViewHandle RDGRenderPassBuilder::request_sampled_view(RDGRenderPassNode::SampledRead& sample) {
    if (sample.view.index == UINT32_MAX) {
        sample.view.index = static_cast<uint32_t>(pass_->sampled_views_.size());
        pass_->sampled_views_.push_back(sample.edge);
    }
    return sample.view;
}

RDGComputePassBuilder& RDGComputePassBuilder::indirect_read(RDGBufferHandle buffer, uint32_t offset, uint32_t size) {
    add_buffer_access(graph_, pass_, buffer, RESOURCE_STATE_INDIRECT_ARGUMENT, false, offset, size);
    return *this;
}
RDGCopyPassBuilder& RDGCopyPassBuilder::read_buffer(RDGBufferHandle buffer, uint32_t offset, uint32_t size) {
    add_buffer_access(graph_, pass_, buffer, RESOURCE_STATE_TRANSFER_SRC, false, offset, size);
    return *this;
}
RDGCopyPassBuilder& RDGCopyPassBuilder::write_buffer(RDGBufferHandle buffer, uint32_t offset, uint32_t size) {
    add_buffer_access(graph_, pass_, buffer, RESOURCE_STATE_TRANSFER_DST, true, offset, size);
    return *this;
}
RDGCopyPassBuilder& RDGCopyPassBuilder::execute(const RDGPassExecuteFunc& execute) {
    pass_->execute_ = execute;
    return *this;
}

RDGRenderPassBuilder& RDGRenderPassBuilder::pass_index(uint32_t x, uint32_t y, uint32_t z) {
    pass_->pass_index_[0] = x;
    pass_->pass_index_[1] = y;
    pass_->pass_index_[2] = z;
    return *this;
}

RDGRenderPassBuilder& RDGRenderPassBuilder::root_signature(RHIRootSignatureRef root_signature) {
    pass_->root_signature_ = root_signature;
    return *this;
}

RDGRenderPassBuilder& RDGRenderPassBuilder::descriptor_set(uint32_t set, RHIDescriptorSetRef descriptor_set) {
    pass_->descriptor_sets_[set] = descriptor_set;
    return *this;
}

RDGRenderPassBuilder& RDGRenderPassBuilder::read(uint32_t set, uint32_t binding, uint32_t index, RDGBufferHandle buffer, uint32_t offset,
                                                 uint32_t size, ResourceType type) {
    RDGBufferEdgeRef edge = graph_->CreateEdge<RDGBufferEdge>();
    edge->state = RESOURCE_STATE_SHADER_RESOURCE;
    edge->offset = offset;
    edge->size = size;
    edge->as_shader_read = true;
    edge->set = set;
    edge->binding = binding;
    edge->index = index;
    edge->type = type;

    graph_->Link(graph_->GetNode(buffer.id()), pass_, edge);

    return *this;
}

RDGRenderPassBuilder& RDGRenderPassBuilder::read(uint32_t set, uint32_t binding, uint32_t index, RDGTextureHandle texture,
                                                 TextureViewType view_type, TextureSubresourceRange subresource) {
    RDGTextureEdgeRef edge = graph_->CreateEdge<RDGTextureEdge>();
    edge->state = RESOURCE_STATE_SHADER_RESOURCE;
    edge->subresource = subresource;
    edge->as_shader_read = true;
    edge->set = set;
    edge->binding = binding;
    edge->index = index;
    edge->type = RESOURCE_TYPE_TEXTURE;
    edge->view_type = view_type;

    graph_->Link(graph_->GetNode(texture.id()), pass_, edge);

    return *this;
}

RDGRenderPassBuilder& RDGRenderPassBuilder::read_write(uint32_t set, uint32_t binding, uint32_t index, RDGBufferHandle buffer, uint32_t offset,
                                                       uint32_t size) {
    RDGBufferEdgeRef edge = graph_->CreateEdge<RDGBufferEdge>();
    edge->state = RESOURCE_STATE_UNORDERED_ACCESS;
    edge->offset = offset;
    edge->size = size;
    edge->as_shader_read_write = true;
    edge->set = set;
    edge->binding = binding;
    edge->index = index;
    edge->type = RESOURCE_TYPE_RW_BUFFER;

    graph_->Link(pass_, graph_->GetNode(buffer.id()), edge);

    return *this;
}

RDGRenderPassBuilder& RDGRenderPassBuilder::read_write(uint32_t set, uint32_t binding, uint32_t index, RDGTextureHandle texture,
                                                       TextureViewType view_type, TextureSubresourceRange subresource) {
    RDGTextureEdgeRef edge = graph_->CreateEdge<RDGTextureEdge>();
    edge->state = RESOURCE_STATE_UNORDERED_ACCESS;
    edge->subresource = subresource;
    edge->as_shader_read_write = true;
    edge->set = set;
    edge->binding = binding;
    edge->index = index;
    edge->type = RESOURCE_TYPE_RW_TEXTURE;
    edge->view_type = view_type;

    graph_->Link(pass_, graph_->GetNode(texture.id()), edge);

    return *this;
}

RDGRenderPassBuilder& RDGRenderPassBuilder::color(uint32_t binding, RDGTextureHandle texture, AttachmentLoadOp load, AttachmentStoreOp store,
                                                  Color4 clear_color, TextureSubresourceRange subresource) {
    RDGTextureEdgeRef edge = graph_->CreateEdge<RDGTextureEdge>();
    edge->state = RESOURCE_STATE_COLOR_ATTACHMENT;
    edge->load_op = load;
    edge->store_op = store;
    edge->clear_color = clear_color;
    edge->subresource = subresource;
    edge->as_color = true;
    edge->binding = binding;
    edge->view_type = subresource.layer_count > 1 ? VIEW_TYPE_2D_ARRAY : VIEW_TYPE_2D;

    graph_->Link(pass_, graph_->GetNode(texture.id()), edge);

    return *this;
}

RDGRenderPassBuilder& RDGRenderPassBuilder::depth_stencil(RDGTextureHandle texture, AttachmentLoadOp load, AttachmentStoreOp store,
                                                          float clear_depth, uint32_t clear_stencil, TextureSubresourceRange subresource,
                                                          bool read_only_depth) {
    RDGTextureEdgeRef edge = graph_->CreateEdge<RDGTextureEdge>();
    edge->state = read_only_depth ? RESOURCE_STATE_SHADER_RESOURCE : RESOURCE_STATE_DEPTH_STENCIL_ATTACHMENT;
    edge->load_op = load;
    edge->store_op = store;
    edge->clear_depth = clear_depth;
    edge->clear_stencil = clear_stencil;
    edge->subresource = subresource;
    edge->as_depth_stencil = true;
    edge->read_only_depth = read_only_depth;
    edge->view_type = subresource.layer_count > 1 ? VIEW_TYPE_2D_ARRAY : VIEW_TYPE_2D;

    // For read-only depth, create edge from resource to pass (like read())
    // For writable depth, create edge from pass to resource (write)
    if (read_only_depth) {
        graph_->Link(graph_->GetNode(texture.id()), pass_, edge);
    } else {
        graph_->Link(pass_, graph_->GetNode(texture.id()), edge);
    }

    return *this;
}

RDGRenderPassBuilder& RDGRenderPassBuilder::output_read(RDGBufferHandle buffer, uint32_t offset, uint32_t size) {
    RDGBufferEdgeRef edge = graph_->CreateEdge<RDGBufferEdge>();
    edge->state = RESOURCE_STATE_SHADER_RESOURCE;
    edge->offset = offset;
    edge->size = size;
    edge->as_output_read = true;
    edge->type = RESOURCE_TYPE_BUFFER;

    graph_->Link(pass_, graph_->GetNode(buffer.id()), edge);

    return *this;
}

RDGRenderPassBuilder& RDGRenderPassBuilder::output_read(RDGTextureHandle texture, TextureSubresourceRange subresource) {
    RDGTextureEdgeRef edge = graph_->CreateEdge<RDGTextureEdge>();
    edge->state = RESOURCE_STATE_SHADER_RESOURCE;
    edge->subresource = subresource;
    edge->as_output_read = true;
    edge->type = RESOURCE_TYPE_TEXTURE;

    graph_->Link(pass_, graph_->GetNode(texture.id()), edge);

    return *this;
}

RDGRenderPassBuilder& RDGRenderPassBuilder::output_read_write(RDGBufferHandle buffer, uint32_t offset, uint32_t size) {
    RDGBufferEdgeRef edge = graph_->CreateEdge<RDGBufferEdge>();
    edge->state = RESOURCE_STATE_UNORDERED_ACCESS;
    edge->offset = offset;
    edge->size = size;
    edge->as_output_read_write = true;
    edge->type = RESOURCE_TYPE_RW_BUFFER;

    graph_->Link(pass_, graph_->GetNode(buffer.id()), edge);

    return *this;
}

RDGRenderPassBuilder& RDGRenderPassBuilder::output_read_write(RDGTextureHandle texture, TextureSubresourceRange subresource) {
    RDGTextureEdgeRef edge = graph_->CreateEdge<RDGTextureEdge>();
    edge->state = RESOURCE_STATE_UNORDERED_ACCESS;
    edge->subresource = subresource;
    edge->as_output_read_write = true;
    edge->type = RESOURCE_TYPE_RW_TEXTURE;

    graph_->Link(pass_, graph_->GetNode(texture.id()), edge);

    return *this;
}

RDGRenderPassBuilder& RDGRenderPassBuilder::execute(RDGPassExecuteFunc execute) {
    pass_->execute_ = std::move(execute);
    return *this;
}

RDGComputePassBuilder& RDGComputePassBuilder::pass_index(uint32_t x, uint32_t y, uint32_t z) {
    pass_->pass_index_[0] = x;
    pass_->pass_index_[1] = y;
    pass_->pass_index_[2] = z;
    return *this;
}

RDGComputePassBuilder& RDGComputePassBuilder::root_signature(RHIRootSignatureRef root_signature) {
    pass_->root_signature_ = root_signature;
    return *this;
}

RDGComputePassBuilder& RDGComputePassBuilder::descriptor_set(uint32_t set, RHIDescriptorSetRef descriptor_set) {
    pass_->descriptor_sets_[set] = descriptor_set;
    return *this;
}

RDGComputePassBuilder& RDGComputePassBuilder::read(uint32_t set, uint32_t binding, uint32_t index, RDGBufferHandle buffer, uint32_t offset,
                                                  uint32_t size, ResourceType type) {
    RDGBufferEdgeRef edge = graph_->CreateEdge<RDGBufferEdge>();
    edge->state = RESOURCE_STATE_SHADER_RESOURCE;
    edge->offset = offset;
    edge->size = size;
    edge->as_shader_read = true;
    edge->set = set;
    edge->binding = binding;
    edge->index = index;
    edge->type = type;

    graph_->Link(graph_->GetNode(buffer.id()), pass_, edge);

    return *this;
}

RDGComputePassBuilder& RDGComputePassBuilder::read(uint32_t set, uint32_t binding, uint32_t index, RDGTextureHandle texture,
                                                   TextureViewType view_type, TextureSubresourceRange subresource) {
    RDGTextureEdgeRef edge = graph_->CreateEdge<RDGTextureEdge>();
    edge->state = RESOURCE_STATE_SHADER_RESOURCE;
    edge->subresource = subresource;
    edge->as_shader_read = true;
    edge->set = set;
    edge->binding = binding;
    edge->index = index;
    edge->type = RESOURCE_TYPE_TEXTURE;
    edge->view_type = view_type;

    graph_->Link(graph_->GetNode(texture.id()), pass_, edge);

    return *this;
}

RDGComputePassBuilder& RDGComputePassBuilder::read_write(uint32_t set, uint32_t binding, uint32_t index, RDGBufferHandle buffer,
                                                         uint32_t offset, uint32_t size) {
    RDGBufferEdgeRef edge = graph_->CreateEdge<RDGBufferEdge>();
    edge->state = RESOURCE_STATE_UNORDERED_ACCESS;
    edge->offset = offset;
    edge->size = size;
    edge->as_shader_read_write = true;
    edge->set = set;
    edge->binding = binding;
    edge->index = index;
    edge->type = RESOURCE_TYPE_RW_BUFFER;

    graph_->Link(pass_, graph_->GetNode(buffer.id()), edge);

    return *this;
}

RDGComputePassBuilder& RDGComputePassBuilder::read_write(uint32_t set, uint32_t binding, uint32_t index, RDGTextureHandle texture,
                                                         TextureViewType view_type, TextureSubresourceRange subresource) {
    RDGTextureEdgeRef edge = graph_->CreateEdge<RDGTextureEdge>();
    edge->state = RESOURCE_STATE_UNORDERED_ACCESS;
    edge->subresource = subresource;
    edge->as_shader_read_write = true;
    edge->set = set;
    edge->binding = binding;
    edge->index = index;
    edge->type = RESOURCE_TYPE_RW_TEXTURE;
    edge->view_type = view_type;

    graph_->Link(pass_, graph_->GetNode(texture.id()), edge);

    return *this;
}

RDGComputePassBuilder& RDGComputePassBuilder::output_read(RDGBufferHandle buffer, uint32_t offset, uint32_t size) {
    RDGBufferEdgeRef edge = graph_->CreateEdge<RDGBufferEdge>();
    edge->state = RESOURCE_STATE_SHADER_RESOURCE;
    edge->offset = offset;
    edge->size = size;
    edge->as_output_read = true;
    edge->type = RESOURCE_TYPE_BUFFER;

    graph_->Link(pass_, graph_->GetNode(buffer.id()), edge);

    return *this;
}

RDGComputePassBuilder& RDGComputePassBuilder::output_read(RDGTextureHandle texture, TextureSubresourceRange subresource) {
    RDGTextureEdgeRef edge = graph_->CreateEdge<RDGTextureEdge>();
    edge->state = RESOURCE_STATE_SHADER_RESOURCE;
    edge->subresource = subresource;
    edge->as_output_read = true;
    edge->type = RESOURCE_TYPE_TEXTURE;

    graph_->Link(pass_, graph_->GetNode(texture.id()), edge);

    return *this;
}

RDGComputePassBuilder& RDGComputePassBuilder::output_read_write(RDGBufferHandle buffer, uint32_t offset, uint32_t size) {
    RDGBufferEdgeRef edge = graph_->CreateEdge<RDGBufferEdge>();
    edge->state = RESOURCE_STATE_UNORDERED_ACCESS;
    edge->offset = offset;
    edge->size = size;
    edge->as_output_read_write = true;
    edge->type = RESOURCE_TYPE_RW_BUFFER;

    graph_->Link(pass_, graph_->GetNode(buffer.id()), edge);

    return *this;
}

RDGComputePassBuilder& RDGComputePassBuilder::output_read_write(RDGTextureHandle texture, TextureSubresourceRange subresource) {
    RDGTextureEdgeRef edge = graph_->CreateEdge<RDGTextureEdge>();
    edge->state = RESOURCE_STATE_UNORDERED_ACCESS;
    edge->subresource = subresource;
    edge->as_output_read_write = true;
    edge->type = RESOURCE_TYPE_RW_TEXTURE;

    graph_->Link(pass_, graph_->GetNode(texture.id()), edge);

    return *this;
}

RDGComputePassBuilder& RDGComputePassBuilder::output_indirect_draw(RDGBufferHandle buffer, uint32_t offset, uint32_t size) {
    RDGBufferEdgeRef edge = graph_->CreateEdge<RDGBufferEdge>();
    edge->state = RESOURCE_STATE_INDIRECT_ARGUMENT;
    edge->offset = offset;
    edge->size = size;
    edge->as_output_indirect_draw = true;
    edge->type = RESOURCE_TYPE_INDIRECT_BUFFER;

    graph_->Link(pass_, graph_->GetNode(buffer.id()), edge);

    return *this;
}

RDGComputePassBuilder& RDGComputePassBuilder::execute(const RDGPassExecuteFunc& execute) {
    pass_->execute_ = execute;
    return *this;
}

RDGRayTracingPassBuilder& RDGRayTracingPassBuilder::pass_index(uint32_t x, uint32_t y, uint32_t z) {
    pass_->pass_index_[0] = x;
    pass_->pass_index_[1] = y;
    pass_->pass_index_[2] = z;
    return *this;
}

RDGRayTracingPassBuilder& RDGRayTracingPassBuilder::root_signature(RHIRootSignatureRef root_signature) {
    pass_->root_signature_ = root_signature;
    return *this;
}

RDGRayTracingPassBuilder& RDGRayTracingPassBuilder::descriptor_set(uint32_t set, RHIDescriptorSetRef descriptor_set) {
    pass_->descriptor_sets_[set] = descriptor_set;
    return *this;
}

RDGRayTracingPassBuilder& RDGRayTracingPassBuilder::read(uint32_t set, uint32_t binding, uint32_t index, RDGBufferHandle buffer,
                                                         uint32_t offset, uint32_t size, ResourceType type) {
    RDGBufferEdgeRef edge = graph_->CreateEdge<RDGBufferEdge>();
    edge->state = RESOURCE_STATE_SHADER_RESOURCE;
    edge->offset = offset;
    edge->size = size;
    edge->as_shader_read = true;
    edge->set = set;
    edge->binding = binding;
    edge->index = index;
    edge->type = type;

    graph_->Link(graph_->GetNode(buffer.id()), pass_, edge);

    return *this;
}

RDGRayTracingPassBuilder& RDGRayTracingPassBuilder::read(uint32_t set, uint32_t binding, uint32_t index, RDGTextureHandle texture,
                                                         TextureViewType view_type, TextureSubresourceRange subresource) {
    RDGTextureEdgeRef edge = graph_->CreateEdge<RDGTextureEdge>();
    edge->state = RESOURCE_STATE_SHADER_RESOURCE;
    edge->subresource = subresource;
    edge->as_shader_read = true;
    edge->set = set;
    edge->binding = binding;
    edge->index = index;
    edge->type = RESOURCE_TYPE_TEXTURE;
    edge->view_type = view_type;

    graph_->Link(graph_->GetNode(texture.id()), pass_, edge);

    return *this;
}

RDGRayTracingPassBuilder& RDGRayTracingPassBuilder::read_write(uint32_t set, uint32_t binding, uint32_t index, RDGBufferHandle buffer,
                                                               uint32_t offset, uint32_t size) {
    RDGBufferEdgeRef edge = graph_->CreateEdge<RDGBufferEdge>();
    edge->state = RESOURCE_STATE_UNORDERED_ACCESS;
    edge->offset = offset;
    edge->size = size;
    edge->as_shader_read_write = true;
    edge->set = set;
    edge->binding = binding;
    edge->index = index;
    edge->type = RESOURCE_TYPE_RW_BUFFER;

    graph_->Link(pass_, graph_->GetNode(buffer.id()), edge);

    return *this;
}

RDGRayTracingPassBuilder& RDGRayTracingPassBuilder::read_write(uint32_t set, uint32_t binding, uint32_t index, RDGTextureHandle texture,
                                                               TextureViewType view_type, TextureSubresourceRange subresource) {
    RDGTextureEdgeRef edge = graph_->CreateEdge<RDGTextureEdge>();
    edge->state = RESOURCE_STATE_UNORDERED_ACCESS;
    edge->subresource = subresource;
    edge->as_shader_read_write = true;
    edge->set = set;
    edge->binding = binding;
    edge->index = index;
    edge->type = RESOURCE_TYPE_RW_TEXTURE;
    edge->view_type = view_type;

    graph_->Link(pass_, graph_->GetNode(texture.id()), edge);

    return *this;
}

RDGRayTracingPassBuilder& RDGRayTracingPassBuilder::output_read(RDGBufferHandle buffer, uint32_t offset, uint32_t size) {
    RDGBufferEdgeRef edge = graph_->CreateEdge<RDGBufferEdge>();
    edge->state = RESOURCE_STATE_SHADER_RESOURCE;
    edge->offset = offset;
    edge->size = size;
    edge->as_output_read = true;
    edge->type = RESOURCE_TYPE_BUFFER;

    graph_->Link(pass_, graph_->GetNode(buffer.id()), edge);

    return *this;
}

RDGRayTracingPassBuilder& RDGRayTracingPassBuilder::output_read(RDGTextureHandle texture, TextureSubresourceRange subresource) {
    RDGTextureEdgeRef edge = graph_->CreateEdge<RDGTextureEdge>();
    edge->state = RESOURCE_STATE_SHADER_RESOURCE;
    edge->subresource = subresource;
    edge->as_output_read = true;
    edge->type = RESOURCE_TYPE_TEXTURE;

    graph_->Link(pass_, graph_->GetNode(texture.id()), edge);

    return *this;
}

RDGRayTracingPassBuilder& RDGRayTracingPassBuilder::output_read_write(RDGBufferHandle buffer, uint32_t offset, uint32_t size) {
    RDGBufferEdgeRef edge = graph_->CreateEdge<RDGBufferEdge>();
    edge->state = RESOURCE_STATE_UNORDERED_ACCESS;
    edge->offset = offset;
    edge->size = size;
    edge->as_output_read_write = true;
    edge->type = RESOURCE_TYPE_RW_BUFFER;

    graph_->Link(pass_, graph_->GetNode(buffer.id()), edge);

    return *this;
}

RDGRayTracingPassBuilder& RDGRayTracingPassBuilder::output_read_write(RDGTextureHandle texture, TextureSubresourceRange subresource) {
    RDGTextureEdgeRef edge = graph_->CreateEdge<RDGTextureEdge>();
    edge->state = RESOURCE_STATE_UNORDERED_ACCESS;
    edge->subresource = subresource;
    edge->as_output_read_write = true;
    edge->type = RESOURCE_TYPE_RW_TEXTURE;

    graph_->Link(pass_, graph_->GetNode(texture.id()), edge);

    return *this;
}

RDGRayTracingPassBuilder& RDGRayTracingPassBuilder::execute(const RDGPassExecuteFunc& execute) {
    pass_->execute_ = execute;
    return *this;
}

RDGPresentPassBuilder& RDGPresentPassBuilder::texture(RDGTextureHandle texture, TextureSubresourceLayers subresource) {
    RDGTextureEdgeRef edge = graph_->CreateEdge<RDGTextureEdge>();
    edge->state = RESOURCE_STATE_TRANSFER_SRC;
    edge->subresource_layer = subresource;
    edge->subresource = {subresource.aspect, subresource.mip_level, 1, subresource.base_array_layer, subresource.layer_count};

    graph_->Link(graph_->GetNode(texture.id()), pass_, edge);

    return *this;
}

RDGPresentPassBuilder& RDGPresentPassBuilder::present_texture(RDGTextureHandle texture) {
    RDGTextureEdgeRef edge = graph_->CreateEdge<RDGTextureEdge>();
    edge->state = RESOURCE_STATE_PRESENT;
    edge->as_present = true;

    graph_->Link(graph_->GetNode(texture.id()), pass_, edge);

    return *this;
}

RDGCopyPassBuilder& RDGCopyPassBuilder::from(RDGTextureHandle texture, TextureSubresourceLayers subresource) {
    RDGTextureEdgeRef edge = graph_->CreateEdge<RDGTextureEdge>();
    edge->state = RESOURCE_STATE_TRANSFER_SRC;
    edge->subresource_layer = subresource;
    edge->subresource = {subresource.aspect, subresource.mip_level, 1, subresource.base_array_layer, subresource.layer_count};
    edge->as_transfer_src = true;

    graph_->Link(graph_->GetNode(texture.id()), pass_, edge);

    return *this;
}

RDGCopyPassBuilder& RDGCopyPassBuilder::to(RDGTextureHandle texture, TextureSubresourceLayers subresource) {
    RDGTextureEdgeRef edge = graph_->CreateEdge<RDGTextureEdge>();
    edge->state = RESOURCE_STATE_TRANSFER_DST;
    edge->subresource_layer = subresource;
    edge->subresource = {subresource.aspect, subresource.mip_level, 1, subresource.base_array_layer, subresource.layer_count};
    edge->as_transfer_dst = true;

    graph_->Link(pass_, graph_->GetNode(texture.id()), edge);

    return *this;
}

RDGCopyPassBuilder& RDGCopyPassBuilder::generate_mips() {
    pass_->generate_mip_ = true;
    return *this;
}

RDGCopyPassBuilder& RDGCopyPassBuilder::output_read(RDGTextureHandle texture, TextureSubresourceLayers subresource) {
    RDGTextureEdgeRef edge = graph_->CreateEdge<RDGTextureEdge>();
    edge->state = RESOURCE_STATE_SHADER_RESOURCE;
    edge->subresource_layer = subresource;
    edge->subresource = {subresource.aspect, subresource.mip_level, 1, subresource.base_array_layer, subresource.layer_count};
    edge->as_output_read = true;
    edge->type = RESOURCE_TYPE_TEXTURE;

    graph_->Link(pass_, graph_->GetNode(texture.id()), edge);

    return *this;
}

RDGCopyPassBuilder& RDGCopyPassBuilder::output_read_write(RDGTextureHandle texture, TextureSubresourceLayers subresource) {
    RDGTextureEdgeRef edge = graph_->CreateEdge<RDGTextureEdge>();
    edge->state = RESOURCE_STATE_UNORDERED_ACCESS;
    edge->subresource_layer = subresource;
    edge->subresource = {subresource.aspect, subresource.mip_level, 1, subresource.base_array_layer, subresource.layer_count};
    edge->as_output_read_write = true;
    edge->type = RESOURCE_TYPE_RW_TEXTURE;

    graph_->Link(pass_, graph_->GetNode(texture.id()), edge);

    return *this;
}

void RDGBuilder::export_graphviz(std::string path) {
    compile();
    std::ofstream out(path);
    if (!out.is_open()) {
        ERR(LogRDGBuilder, "Failed to open file for graphviz export: {}", path.c_str());
        return;
    }

    out << "digraph RDG {\n";
    out << "    rankdir=LR;\n";
    out << "    node [fontname=\"Arial\"];\n";
    out << "    edge [fontname=\"Arial\", fontsize=10];\n";

    // Passes and their edges
    black_board_.for_each_pass([&](RDGPassNodeRef pass) {
        std::string color = "orange";
        if (pass->node_type() == RDG_PASS_NODE_TYPE_COMPUTE) color = "yellow";
        else if (pass->node_type() == RDG_PASS_NODE_TYPE_COPY) color = "lightgrey";
        else if (pass->node_type() == RDG_PASS_NODE_TYPE_PRESENT) color = "lightblue";
        else if (pass->node_type() == RDG_PASS_NODE_TYPE_RAY_TRACING) color = "violet";

        std::string label = pass->name();
        if (pass->is_culled()) { color = "grey"; label += " (culled)"; }
        else label = std::to_string(pass->execution_index()) + ": " + label;
        out << std::format("    \"{}\" [shape=rectangle, style=filled, fillcolor={}, label=\"{}\"];\n", pass->name(), color, label);

        // Writes (Pass -> Resource)
        for (auto* edge : pass->OutEdges<RDGTextureEdge>()) {
            auto* texture = edge->To<RDGTextureNode>();
            std::string label = "Write";
            if (edge->as_color) label = "Color";
            else if (edge->as_depth_stencil) label = "Depth";
            else if (edge->as_shader_read_write) label = "UAV";
            else if (edge->as_transfer_dst) label = "Transfer";
            
            out << std::format("    \"{}\" -> \"{}\" [label=\"{}\", color=red];\n", pass->name(), texture->name(), label);
        }
        for (auto* edge : pass->OutEdges<RDGBufferEdge>()) {
            auto* buffer = edge->To<RDGBufferNode>();
            out << std::format("    \"{}\" -> \"{}\" [label=\"Write\", color=red];\n", pass->name(), buffer->name());
        }

        // Reads (Resource -> Pass)
        for (auto* edge : pass->InEdges<RDGTextureEdge>()) {
            auto* texture = edge->From<RDGTextureNode>();
            std::string label = "Read";
            if (edge->as_shader_read) label = "SRV";
            else if (edge->as_transfer_src) label = "Transfer";
            else if (edge->as_present) label = "Present";

            out << std::format("    \"{}\" -> \"{}\" [label=\"{}\", color=blue];\n", texture->name(), pass->name(), label);
        }
        for (auto* edge : pass->InEdges<RDGBufferEdge>()) {
            auto* buffer = edge->From<RDGBufferNode>();
            out << std::format("    \"{}\" -> \"{}\" [label=\"Read\", color=blue];\n", buffer->name(), pass->name());
        }
    });

    // Textures (Nodes only)
    black_board_.for_each_texture([&](RDGTextureNodeRef texture) {
        out << std::format("    \"{}\" [shape=box, style=filled, fillcolor=lightgreen, label=\"{}\\n{}\"];\n", 
            texture->name(), texture->name(), "Texture");
    });

    // Buffers (Nodes only)
    black_board_.for_each_buffer([&](RDGBufferNodeRef buffer) {
        out << std::format("    \"{}\" [shape=cylinder, style=filled, fillcolor=lightcyan, label=\"{}\\n{}\"];\n", 
            buffer->name(), buffer->name(), "Buffer");
    });

    out << "}\n";
    out.close();
    INFO(LogRDGBuilder, "Exported RDG to {}", path.c_str());
}
