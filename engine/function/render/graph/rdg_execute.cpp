#include "engine/function/render/graph/rdg_builder.h"

#include "engine/core/log/Log.h"
#include "engine/core/memory/memory.h"
#include "engine/core/utils/profile_pix.h"
#include "engine/core/utils/profile_probe.h"
#include "engine/core/utils/profiler.h"
#include "engine/function/render/graph/rdg_pool.h"
#include "engine/function/render/rhi/rhi.h"
#include "engine/function/render/rhi/rhi_resource.h"
#include "engine/main/engine_context.h"

#include <algorithm>
#include <memory_resource>

DEFINE_LOG_TAG(LogRDGExecution, "RDGExecution");

RDGExecution::RDGExecution(RDGBuilder& builder, uint32_t frame_slot, RDGResourcePool* pool)
    : builder_(builder), pool_(pool), frame_slot_(frame_slot),
      textures_(builder.graph_->node_count()), buffers_(builder.graph_->node_count()) {}

RDGExecution::~RDGExecution() {
    if (!pool_) return;
    for (const auto& allocation : textures_) {
        if (allocation.owned && allocation.resource) pool_->discard_texture_views(allocation.resource.get());
    }
}

bool RDGExecution::record_async_pipeline(std::vector<RDGQueueCommands>& steps) {
    steps.clear();
    if (!builder_.compiled_) return false;
    const auto new_commands = [] { return std::make_shared<RHICommandList>(CommandListInfo{}); };
    const auto depends_on = [&](RDGPassNodeRef consumer, RDGPassNodeRef producer) {
        const auto dependencies = builder_.compiled_dependencies_.find(consumer->ID());
        return dependencies != builder_.compiled_dependencies_.end() &&
            std::ranges::find(dependencies->second, producer->ID()) != dependencies->second.end();
    };
    const auto reused = [&](RDGPassNodeRef pass) {
        return std::ranges::find(reused_passes_, pass->ID()) != reused_passes_.end();
    };
    const auto can_overlap = [&](RDGPassNodeRef compute, RDGPassNodeRef graphics) {
        if (graphics->has_side_effects_ || graphics->node_type() == RDG_PASS_NODE_TYPE_PRESENT ||
            depends_on(graphics, compute) || depends_on(compute, graphics)) return false;
        if (reused(graphics)) return true;
        for (const auto& [compute_edge, compute_texture] : compute->texture_edges_)
            for (const auto& [graphics_edge, graphics_texture] : graphics->texture_edges_)
                if (builder_.resource_key(compute_texture) == builder_.resource_key(graphics_texture) &&
                    (!compute_edge->as_shader_read || !graphics_edge->as_shader_read ||
                        compute_edge->is_output() || graphics_edge->is_output() ||
                        compute_edge->state != RESOURCE_STATE_SHADER_RESOURCE ||
                        graphics_edge->state != RESOURCE_STATE_SHADER_RESOURCE)) return false;
        const auto backing = [this](RDGBufferNodeRef node) -> const RHIBuffer* {
            const auto& buffer = bound_buffer(node);
            if (!buffer) return nullptr;
            const auto allocation = buffer->get_backing_buffer();
            return allocation ? allocation.get() : buffer.get();
        };
        for (const auto& [compute_edge, compute_buffer] : compute->buffer_edges_) {
            const auto* compute_backing = backing(compute_buffer);
            for (const auto& [graphics_edge, graphics_buffer] : graphics->buffer_edges_) {
                if (builder_.resource_key(compute_buffer) != builder_.resource_key(graphics_buffer) &&
                    (!compute_backing || compute_backing != backing(graphics_buffer))) continue;
                if (!compute_edge->as_shader_read || !graphics_edge->as_shader_read ||
                    compute_edge->is_output() || graphics_edge->is_output() ||
                    compute_edge->state != graphics_edge->state || compute_edge->type != graphics_edge->type) return false;
            }
        }
        return true;
    };
    const auto& passes = builder_.execution_passes_;
    const auto count = passes.size();
    std::vector<RDGPassNodeRef> recording_order;
    std::vector<RHICommandListRef> commands;
    std::vector<std::pair<RHICommandListRef, RHICommandListRef>> async_barriers;
    RHICommandListRef graphics;
    size_t cursor = 0;
    const auto append = [&](size_t index, const RHICommandListRef& list) {
        recording_order.push_back(passes[index]);
        commands[index] = list;
    };
    for (size_t i = 0; i < count; ++i) {
        auto* candidate = passes[i];
        if (!candidate->uses_async_compute() || candidate->has_side_effects_ || reused(candidate)) continue;

        size_t begin = i, end = i + 1;
        while (begin > cursor && can_overlap(candidate, passes[begin - 1])) --begin;
        while (end < count && !passes[end]->uses_async_compute() && can_overlap(candidate, passes[end])) ++end;
        // A graphics input to the join can sometimes move into the window even
        // when it was originally sorted before the compute input producer.
        std::optional<size_t> deferred_render;
        if (end < count) {
            for (size_t index = begin; index > cursor;) {
                auto* sibling = passes[--index];
                if (sibling->node_type() != RDG_PASS_NODE_TYPE_RENDER || reused(sibling) ||
                    !depends_on(passes[end], sibling) || !can_overlap(candidate, sibling)) continue;
                const auto crossed = std::span(passes).subspan(index + 1, begin - index - 1);
                if (std::ranges::none_of(crossed, [&](auto* pass) {
                        return pass->has_side_effects_ || pass->node_type() == RDG_PASS_NODE_TYPE_PRESENT ||
                            depends_on(pass, sibling);
                    })) {
                    deferred_render = index;
                    break;
                }
            }
        }
        const auto parallel_work = std::span(passes).subspan(begin, end - begin);
        const bool require_render_input = candidate->async_compute_policy_ == RDGAsyncComputePolicy::RequireRenderInput;
        if (!deferred_render && std::ranges::none_of(parallel_work, [&](auto* pass) {
                if (pass == candidate || reused(pass)) return false;
                return !require_render_input || (end < count && pass->node_type() == RDG_PASS_NODE_TYPE_RENDER &&
                    depends_on(passes[end], pass));
            })) continue;

        if (!graphics) {
            graphics = new_commands();
            recording_order.reserve(count);
            commands.resize(count + 1);
            async_barriers.resize(count);
        }
        for (; cursor < begin; ++cursor)
            if (!deferred_render || cursor != *deferred_render) append(cursor, graphics);
        auto compute = new_commands();
        auto after_join = new_commands();
        auto parallel = new_commands();
        // Plan shared read transitions on Graphics before either queue starts.
        append(i, compute);
        async_barriers[i] = {graphics, after_join};
        if (deferred_render) append(*deferred_render, parallel);
        for (; cursor < end; ++cursor)
            if (cursor != i) append(cursor, parallel);
        steps.push_back({graphics, compute, parallel});
        graphics = std::move(after_join);
        i = end - 1;
    }
    if (steps.empty()) return true;
    for (; cursor < count; ++cursor) append(cursor, graphics);
    steps.push_back({graphics, {}, {}});
    commands.back() = graphics;
    // Graphics performs transitions around the fork and join. Compute lists only dispatch.
    return prepare_pipeline([&](uint32_t index) { return commands[index]; }, true,
        [&](uint32_t index, bool after) {
            const auto& [before_fork, after_join] = async_barriers[index];
            return before_fork ? (after ? after_join : before_fork) : commands[index];
        }, recording_order);
}

bool RDGExecution::prepare_pipeline(const std::function<RHICommandListRef(uint32_t)>& command_for_pass,
    bool validate_access, const std::function<RHICommandListRef(uint32_t, bool)>& command_for_barrier,
    std::span<const RDGPassNodeRef> recording_order) {
    if (!builder_.compiled_) return false;
    builder_.compile_info_.error.clear();
    for (const auto& [id, lifetime] : builder_.resource_lifetimes_) {
        auto* texture = dynamic_cast<RDGTextureNode*>(builder_.graph_->GetNode(id));
        if (texture && texture->is_imported() && !bound_texture(texture)) {
            builder_.compile_info_.error = "RDG external texture '" + texture->name() + "' is unbound before " +
                builder_.execution_passes_[lifetime.first_use]->name();
            ERR(LogRDGExecution, "{}", builder_.compile_info_.error);
            return false;
        }
        auto* buffer = dynamic_cast<RDGBufferNode*>(builder_.graph_->GetNode(id));
        if (buffer && buffer->is_imported() && !bound_buffer(buffer)) {
            builder_.compile_info_.error = "RDG external buffer '" + buffer->name() + "' is unbound before " +
                builder_.execution_passes_[lifetime.first_use]->name();
            ERR(LogRDGExecution, "{}", builder_.compile_info_.error);
            return false;
        }
    }
    for (const auto& entry : builder_.extracted_textures_) {
        auto* node = static_cast<RDGTextureNode*>(builder_.graph_->GetNode(entry.first));
        if (node->is_imported() && !bound_texture(node)) {
            builder_.compile_info_.error = "RDG extracted texture '" + node->name() + "' is unbound";
            ERR(LogRDGExecution, "{}", builder_.compile_info_.error);
            return false;
        }
    }
    for (const auto& entry : builder_.extracted_buffers_) {
        auto* node = static_cast<RDGBufferNode*>(builder_.graph_->GetNode(entry.first));
        if (node->is_imported() && !bound_buffer(node)) {
            builder_.compile_info_.error = "RDG extracted buffer '" + node->name() + "' is unbound";
            ERR(LogRDGExecution, "{}", builder_.compile_info_.error);
            return false;
        }
    }
    for (auto* pass : builder_.execution_passes_) {
        if (validate_access && pass->node_type() == RDG_PASS_NODE_TYPE_COPY && static_cast<RDGCopyPassNode*>(pass)->generate_mip_) {
            builder_.compile_info_.error = "RDG mip generation requires a compute pass per mip: " + pass->name();
            ERR(LogRDGExecution, "{}", builder_.compile_info_.error);
            return false;
        }
    }
    TextureStateMap textures;
    BufferStateMap buffers;
    begin_profile();
    if (recording_order.empty()) recording_order = builder_.execution_passes_;
    for (auto* pass : recording_order) {
        if (std::ranges::find(reused_passes_, pass->ID()) != reused_passes_.end()) continue;
        pass_descriptors_ = pass->descriptor_sets_;
        auto command = command_for_pass(pass->execution_index());
        if (!command) return false;

        auto profile_context = ProfileSession::context();
        profile_context.pass_id = pass->ID();
        ProfileContextScope profile_scope(profile_context);
        PROFILE_SCOPE("RDGPass");
        command->gpu_timestamp_begin(pass->name());
        command->push_event(make_profile_pix_marker(pass->ID(), pass->name()));
        {
            ProfileProbe probe("RDG_PreBarriers");
            plan_pass_barriers(pass, command_for_barrier ? command_for_barrier(pass->execution_index(), false) : command, textures, buffers, false);
        }
        if (!builder_.compile_info_.error.empty()) return false;
        if (validate_access) {
            ProfileProbe probe("RDG_BuildAccessChecks");
            validate_pass_accesses(pass, command);
        }
        switch (pass->node_type()) {
            case RDG_PASS_NODE_TYPE_RENDER: execute_pass(static_cast<RDGRenderPassNodeRef>(pass), command); break;
            case RDG_PASS_NODE_TYPE_COMPUTE: execute_pass(static_cast<RDGComputePassNodeRef>(pass), command); break;
            case RDG_PASS_NODE_TYPE_RAY_TRACING: execute_pass(static_cast<RDGRayTracingPassNodeRef>(pass), command); break;
            case RDG_PASS_NODE_TYPE_PRESENT: execute_pass(static_cast<RDGPresentPassNodeRef>(pass), command); break;
            case RDG_PASS_NODE_TYPE_COPY: execute_pass(static_cast<RDGCopyPassNodeRef>(pass), command); break;
            default: FATAL(LogRDGExecution, "Unsupported RDG pass type!");
        }
        command->set_access_checks({}, {});
        if (command->has_unplanned_commands())
            builder_.compile_info_.error = "RDG pass '" + pass->name() + "' issued a manual barrier or mip generation";
        if (!builder_.compile_info_.error.empty()) {
            ERR(LogRDGExecution, "{}", builder_.compile_info_.error);
            return false;
        }
        {
            ProfileProbe probe("RDG_PostBarriers");
            plan_pass_barriers(pass, command_for_barrier ? command_for_barrier(pass->execution_index(), true) : command, textures, buffers, true);
        }
        if (!builder_.compile_info_.error.empty()) return false;
        command->pop_event();
        command->gpu_timestamp_end();
        release_pass_views();
    }

    auto finish = command_for_pass(static_cast<uint32_t>(builder_.execution_passes_.size()));
    if (!finish) return false;
    for (const auto& [id, state] : builder_.final_texture_states_) {
        auto* node = static_cast<RDGTextureNode*>(builder_.graph_->GetNode(id));
        if (!resolve(node)) return false;
        plan_texture_barriers(node, {}, state, finish, textures);
    }
    if (pool_) {
        for (auto* pass : builder_.execution_passes_) {
            pass->for_each_texture([&](RDGTextureEdgeRef, RDGTextureNodeRef node) {
                auto& allocation = textures_[node->ID()];
                if (node->is_imported() || node->is_exported_ || !allocation.resource || allocation.reusable) return;
                plan_texture_barriers(node, {}, RESOURCE_STATE_COMMON, finish, textures);
                allocation.state = RESOURCE_STATE_COMMON;
                allocation.reusable = true;
                reusable_textures_.emplace_back(node->ID(), node->get_info());
            });
            pass->for_each_buffer([&](RDGBufferEdgeRef, RDGBufferNodeRef node) {
                auto& allocation = buffers_[node->ID()];
                if (node->is_imported() || node->is_exported_ || !allocation.resource) return;
                // DX12 buffers decay to COMMON after their ExecuteCommandLists completes.
                allocation.state = RESOURCE_STATE_COMMON;
                allocation.reusable = true;
            });
        }
    }
    for (auto& [id, output] : builder_.extracted_textures_)
        *output = resolve(static_cast<RDGTextureNode*>(builder_.graph_->GetNode(id)));
    for (auto& [id, output] : builder_.extracted_buffers_)
        *output = resolve(static_cast<RDGBufferNode*>(builder_.graph_->GetNode(id)));
    pass_descriptors_.fill({});
    end_profile();
    builder_.reset_executed_graph();
    prepared_ = true;
    return true;
}

bool RDGExecution::bind_external_texture(RDGTextureHandle handle, const RHITextureRef& texture) {
    auto* node = dynamic_cast<RDGTextureNode*>(builder_.graph_->GetNode(handle.id()));
    if (!builder_.compiled_ || !node || !node->is_imported() || bound_texture(node) || !texture ||
        node->info_ != texture->get_info()) {
        return false;
    }
    for (const auto& [id, lifetime] : builder_.resource_lifetimes_) {
        auto* other = dynamic_cast<RDGTextureNode*>(builder_.graph_->GetNode(id));
        if (other && other != node && bound_texture(other) == texture && builder_.resource_key(other) != builder_.resource_key(node)) return false;
    }
    textures_[node->ID()].resource = texture;
    return true;
}

bool RDGExecution::bind_external_buffer(RDGBufferHandle handle, const RHIBufferRef& buffer) {
    auto* node = dynamic_cast<RDGBufferNode*>(builder_.graph_->GetNode(handle.id()));
    if (!builder_.compiled_ || !node || !node->is_imported() || bound_buffer(node) || !buffer) return false;
    const auto& actual = buffer->get_info(); const auto& expected = node->info_;
    if (actual.size < expected.size || actual.stride != expected.stride || actual.memory_usage != expected.memory_usage ||
        (actual.type & expected.type) != expected.type) return false;
    const auto backing = buffer->get_backing_buffer();
    const auto* physical = backing ? backing.get() : buffer.get();
    const auto offset = buffer->get_buffer_offset();
    for (const auto& [id, lifetime] : builder_.resource_lifetimes_) {
        auto* other = dynamic_cast<RDGBufferNode*>(builder_.graph_->GetNode(id));
        if (!other || other == node || builder_.resource_key(other) == builder_.resource_key(node)) continue;
        const auto& other_buffer = bound_buffer(other);
        if (!other_buffer) continue;
        const auto other_backing = other_buffer->get_backing_buffer();
        if ((other_backing ? other_backing.get() : other_buffer.get()) != physical) continue;
        const auto other_offset = other_buffer->get_buffer_offset();
        if (offset <= other_offset ? other_offset - offset < expected.size :
            offset - other_offset < other->get_info().size) return false;
    }
    buffers_[node->ID()].resource = buffer;
    return true;
}

bool RDGExecution::reuse_imported_outputs(RDGRenderPassHandle handle) {
    if (!builder_.compiled_) return false;
    auto* pass = dynamic_cast<RDGRenderPassNode*>(builder_.graph_->GetNode(handle.id()));
    if (!pass || pass->is_culled() || pass->has_side_effects_) return false;
    if (std::ranges::any_of(pass->buffer_edges_, [](const auto& access) {
            return access.first->as_shader_read_write || access.first->is_output();
        })) return false;

    // Attachment writes are pre-pass barriers. is_output() only tracks explicit output barriers.
    const auto writes_texture = [](RDGPassNodeRef writer, RDGTextureEdgeRef edge) {
        return edge->as_color || (edge->as_depth_stencil && !edge->read_only_depth) ||
            edge->as_shader_read_write || edge->as_transfer_dst || edge->is_output() ||
            (edge->as_present && writer->node_type() == RDG_PASS_NODE_TYPE_PRESENT && writer->InEdges<RDGTextureEdge>().size() > 1);
    };
    bool has_output = false;
    for (const auto& [edge, texture] : pass->texture_edges_) {
        if (!writes_texture(pass, edge)) continue;
        if (!texture->is_imported() || !bound_texture(texture) || (!edge->as_color && !edge->as_depth_stencil) ||
            edge->load_op != ATTACHMENT_LOAD_OP_CLEAR || edge->store_op != ATTACHMENT_STORE_OP_STORE) return false;
        const auto uses = builder_.texture_usages_.find(builder_.resource_key(texture));
        if (uses == builder_.texture_usages_.end() || std::ranges::any_of(uses->second, [&](const auto& use) {
                return use.first != pass && !use.first->is_culled() && writes_texture(use.first, use.second);
            })) return false;
        has_output = true;
    }
    if (!has_output) return false;
    reused_passes_.push_back(pass->ID());
    return true;
}

void RDGExecution::plan_texture_barriers(RDGTextureNodeRef node, TextureSubresourceRange range, RHIResourceState state,
    const RHICommandListRef& command, TextureStateMap& textures) {
    auto resource = resolve(node);
    if (!resource) {
        builder_.compile_info_.error = "RDG could not allocate texture '" + node->name() + "'";
        ERR(LogRDGExecution, "{}", builder_.compile_info_.error);
        return;
    }
    const auto& defaults = resource->get_default_subresource_range();
    auto [found, inserted] = textures.try_emplace(resource.get());
    auto& current = found->second;
    if (inserted) {
        current.resource = resource;
        current.mips = defaults.level_count;
        current.layers = defaults.layer_count;
        current.aspects = is_depth_stencil_format(resource->get_info().format) ? TEXTURE_ASPECT_DEPTH_STENCIL : defaults.aspect;
        current.subresources.assign(size_t(current.mips) * current.layers *
            (current.aspects == TEXTURE_ASPECT_DEPTH_STENCIL ? 2 : 1), node->is_imported() ? node->init_state_ : textures_[node->ID()].state);
    }
    const auto mip_end = range.level_count ? range.base_mip_level + range.level_count : current.mips;
    const auto layer_end = range.layer_count ? range.base_array_layer + range.layer_count : current.layers;
    const auto aspects = range.aspect ? range.aspect : current.aspects;
    bool uav_barrier = false;
    for (auto aspect : {TEXTURE_ASPECT_COLOR, TEXTURE_ASPECT_DEPTH, TEXTURE_ASPECT_STENCIL}) {
        if (!(aspects & current.aspects & aspect)) continue;
        const auto plane = aspect == TEXTURE_ASPECT_STENCIL && current.aspects == TEXTURE_ASPECT_DEPTH_STENCIL ? 1u : 0u;
        for (auto layer = range.base_array_layer; layer < layer_end; ++layer) {
            for (auto mip = range.base_mip_level; mip < mip_end; ++mip) {
                auto& previous = current.subresources[(plane * current.layers + layer) * current.mips + mip];
                if (previous != state) {
                    command->texture_barrier({resource, previous, state, {aspect, mip, 1, layer, 1}});
                    previous = state;
                } else if (state == RESOURCE_STATE_UNORDERED_ACCESS) {
                    uav_barrier = true;
                }
            }
        }
    }
    if (uav_barrier) command->texture_barrier({resource, state, state, range});
}

void RDGExecution::plan_pass_barriers(RDGPassNodeRef pass, const RHICommandListRef& command,
    TextureStateMap& textures, BufferStateMap& buffers, bool after) {
    const bool present_copy = pass->node_type() == RDG_PASS_NODE_TYPE_PRESENT && pass->InEdges<RDGTextureEdge>().size() > 1;
    std::optional<NodeID> read_only_depth;
    if (!after && pass->node_type() == RDG_PASS_NODE_TYPE_RENDER) {
        for (const auto& [edge, node] : pass->texture_edges_) {
            if (edge->read_only_depth) {
                read_only_depth = builder_.resource_key(node);
                break;
            }
        }
    }
    pass->for_each_texture([&](RDGTextureEdgeRef edge, RDGTextureNodeRef node) {
        auto state = edge->state;
        if (edge->as_present) {
            if (after && !present_copy) return;
            state = present_copy && !after ? RESOURCE_STATE_TRANSFER_DST : RESOURCE_STATE_PRESENT;
        } else if (edge->is_output() != after) {
            return;
        }
        auto range = edge->subresource;
        if (edge->as_color || edge->as_depth_stencil) range.level_count = 1;
        if (state == RESOURCE_STATE_SHADER_RESOURCE && read_only_depth == builder_.resource_key(node))
            state = RESOURCE_STATE_DEPTH_STENCIL_READ;
        plan_texture_barriers(node, range, state, command, textures);
    });
    for (const auto& [edge, node] : pass->buffer_barriers_[after]) {
        auto resource = resolve(node);
        if (!resource) {
            builder_.compile_info_.error = "RDG could not allocate buffer '" + node->name() + "'";
            ERR(LogRDGExecution, "{}", builder_.compile_info_.error);
            continue;
        }
        if (auto backing = resource->get_backing_buffer()) resource = std::move(backing);
        const auto state = edge->as_shader_read && edge->type == RESOURCE_TYPE_UNIFORM_BUFFER ?
            RESOURCE_STATE_VERTEX_BUFFER : edge->state;
        auto [iter, inserted] = buffers.try_emplace(resource.get(), node->is_imported() ? node->init_state_ : buffers_[node->ID()].state);
        auto& previous = iter->second;
        if (previous != state || state == RESOURCE_STATE_UNORDERED_ACCESS) {
            command->buffer_barrier({resource, previous, state});
            previous = state;
        }
    }
}

void RDGExecution::validate_pass_accesses(RDGPassNodeRef pass, const RHICommandListRef& command) {
    struct AccessChecks {
        std::pmr::monotonic_buffer_resource storage{memory::resource(memory::Category::RenderGraph)};
        std::pmr::unordered_multimap<RHIBuffer*, RHIResourceState> buffers{&storage};
        std::pmr::unordered_multimap<RHITexture*, std::pair<RHIResourceState, TextureSubresourceRange>> textures{&storage};
    };
    auto checks = std::make_shared<AccessChecks>();
    auto& buffer_accesses = checks->buffers;
    auto& texture_accesses = checks->textures;
    buffer_accesses.reserve(pass->buffer_edges_.size());
    texture_accesses.reserve(pass->texture_edges_.size());
    pass->for_each_buffer([&](RDGBufferEdgeRef edge, RDGBufferNodeRef node) {
        if (edge->is_output() && !edge->as_buffer_write) return;
        buffer_accesses.emplace(resolve(node).get(), edge->as_shader_read && edge->type == RESOURCE_TYPE_UNIFORM_BUFFER ?
            RESOURCE_STATE_VERTEX_BUFFER : edge->state);
    });
    pass->for_each_texture([&](RDGTextureEdgeRef edge, RDGTextureNodeRef node) {
        if (edge->is_output()) return;
        auto range = edge->subresource;
        if (edge->as_color || edge->as_depth_stencil) range.level_count = 1;
        auto state = edge->state;
        if (edge->as_present && pass->InEdges<RDGTextureEdge>().size() > 1)
            state = RESOURCE_STATE_TRANSFER_DST;
        auto* resource = resolve(node).get();
        const auto access = std::pair{state, range};
        const auto [begin, end] = texture_accesses.equal_range(resource);
        if (std::none_of(begin, end, [&](const auto& entry) { return entry.second == access; }))
            texture_accesses.emplace(resource, access);
    });
    auto fail = [this, pass](const RHIResource& resource) {
        builder_.compile_info_.error = "RDG pass '" + pass->name() + "' used an undeclared resource: " + resource.get_name();
    };
    command->set_access_checks([checks, fail](const RHIBufferRef& resource, RHIResourceState state) {
        if (!resource) return;
        if (state == RESOURCE_STATE_VERTEX_BUFFER &&
            (resource->get_info().type & RESOURCE_TYPE_UNIFORM_BUFFER) &&
            resource->get_info().memory_usage != MEMORY_USAGE_GPU_ONLY) return;
        const auto [begin, end] = checks->buffers.equal_range(resource.get());
        if (std::none_of(begin, end, [state](const auto& entry) { return entry.second == state; })) fail(*resource);
    }, [checks, fail](const RHITextureRef& resource, RHIResourceState state, TextureSubresourceRange range) {
        if (!resource) return;
        const auto& defaults = resource->get_default_subresource_range();
        const auto mip_end = range.level_count ? range.base_mip_level + range.level_count : defaults.level_count;
        const auto layer_end = range.layer_count ? range.base_array_layer + range.layer_count : defaults.layer_count;
        const auto [begin, end] = checks->textures.equal_range(resource.get());
        for (auto layer = range.base_array_layer; layer < layer_end; ++layer) {
            for (auto mip = range.base_mip_level; mip < mip_end; ++mip) {
                if (std::none_of(begin, end, [&](const auto& entry) {
                    const auto& [usage, declared] = entry.second;
                    return usage == state && mip >= declared.base_mip_level && layer >= declared.base_array_layer &&
                        (!declared.level_count || mip - declared.base_mip_level < declared.level_count) &&
                        (!declared.layer_count || layer - declared.base_array_layer < declared.layer_count);
                })) return fail(*resource);
            }
        }
    });
}

void RDGExecution::prepare_descriptor_set(RDGPassNodeRef pass) {
    pass->for_each_texture([&](RDGTextureEdgeRef edge, RDGTextureNodeRef texture) {
        // For compute passes, read_write textures are output edges but still need descriptors
        // For render passes, pure output edges (color/depth) don't need descriptor set binding
        bool needs_descriptor = edge->as_shader_read || edge->as_shader_read_write;
        if (!needs_descriptor) return;
        
        auto view = acquire_view({
            .texture = resolve(texture),
            .format = texture->get_info().format,
            .view_type = edge->view_type,
            .subresource = edge->subresource
        });

        if (pass_descriptors_[edge->set] == nullptr && pass->root_signature_ != nullptr) {
            pass_descriptors_[edge->set] = acquire_descriptor(pass->root_signature_, edge->set);
        }

        if (needs_descriptor && pass_descriptors_[edge->set] != nullptr) {
            RHIDescriptorUpdateInfo update_info = {
                .binding = edge->binding,
                .index = edge->index,
                .resource_type = edge->type,
                .texture_view = view
            };
            pass_descriptors_[edge->set]->update_descriptor(update_info);
        }
    });

    pass->for_each_buffer([&](RDGBufferEdgeRef edge, RDGBufferNodeRef buffer) {
        if (!edge->as_shader_read && !edge->as_shader_read_write) return;
        if (pass_descriptors_[edge->set] == nullptr && pass->root_signature_ != nullptr) {
            pass_descriptors_[edge->set] = acquire_descriptor(pass->root_signature_, edge->set);
        }

        if ((edge->as_shader_read || edge->as_shader_read_write) && pass_descriptors_[edge->set] != nullptr) {
            RHIDescriptorUpdateInfo update_info = {
                .binding = edge->binding,
                .index = edge->index,
                .resource_type = edge->type,
                .buffer = resolve(buffer),
                .buffer_offset = edge->offset,
                .buffer_range = edge->size
            };
            pass_descriptors_[edge->set]->update_descriptor(update_info);
        }
    });
}

void RDGExecution::prepare_render_target(RDGRenderPassNodeRef pass, RHIRenderPassInfo& render_pass_info) {
    pass->for_each_texture([&](RDGTextureEdgeRef edge, RDGTextureNodeRef texture) {
        if (edge->is_output()) return;
        if (!(edge->as_color || edge->as_depth_stencil)) return;

        auto view = acquire_view({
            .texture = resolve(texture),
            .format = texture->get_info().format,
            .view_type = edge->view_type,
            .subresource = edge->subresource
        });

        if (edge->as_color) {
            render_pass_info.extent = {texture->get_info().extent.width, texture->get_info().extent.height};
            render_pass_info.layers = edge->subresource.layer_count > 0 ? edge->subresource.layer_count : 1;

            render_pass_info.color_attachments[edge->binding] = {
                .texture_view = view,
                .load_op = edge->load_op,
                .store_op = edge->store_op,
                .clear_color = edge->clear_color
            };
        } else if (edge->as_depth_stencil) {
            render_pass_info.extent = {texture->get_info().extent.width, texture->get_info().extent.height};
            render_pass_info.layers = edge->subresource.layer_count > 0 ? edge->subresource.layer_count : 1;

            render_pass_info.depth_stencil_attachment = {
                .texture_view = view,
                .load_op = edge->load_op,
                .store_op = edge->store_op,
                .clear_depth = edge->clear_depth,
                .clear_stencil = edge->clear_stencil,
                .read_only = edge->read_only_depth
            };
        }
    });
}

void RDGExecution::release_pass_views() {
    if (pool_) for (auto& view : pass_views_) pool_->texture_views.release({view});
    pass_views_.clear();
}

void RDGExecution::execute_pass(RDGRenderPassNodeRef pass, const RHICommandListRef& command) {
    prepare_descriptor_set(pass);

    std::vector<RHITextureViewRef> sampled_views;
    sampled_views.reserve(pass->sampled_views_.size());
    for (auto* edge : pass->sampled_views_) {
        auto* node = edge->From<RDGTextureNode>();
        auto texture = resolve(node);
        RHITextureViewRef view;
        if (texture) {
            const auto type = texture->get_info().type & RESOURCE_TYPE_TEXTURE_CUBE ? VIEW_TYPE_CUBE : VIEW_TYPE_2D;
            view = EngineContext::rhi()->create_texture_view({
                .texture = texture, .view_type = type, .subresource = edge->subresource
            });
        }
        if (!view) {
            builder_.compile_info_.error = "RDG pass '" + pass->name() + "' could not prepare a sampled view for '" + node->name() + "'";
            return;
        }
        sampled_views.push_back(std::move(view));
    }

    RHIRenderPassInfo render_pass_info = {};
    prepare_render_target(pass, render_pass_info);

    RHIRenderPassRef render_pass = EngineContext::rhi()->create_render_pass(render_pass_info);

    command->begin_render_pass(render_pass);

    RDGPassContext context = {
        .command = command,
        .execution = this,
        .descriptors = pass_descriptors_,
        .frame_slot = frame_slot_,
        .sampled_views = sampled_views
    };
    context.pass_index[0] = pass->pass_index_[0];
    context.pass_index[1] = pass->pass_index_[1];
    context.pass_index[2] = pass->pass_index_[2];
    
    if (pass->execute_) {
        ProfileProbe probe("RDG_RenderCallback");
        pass->execute_(context);
    }

    command->end_render_pass();
}

void RDGExecution::execute_pass(RDGComputePassNodeRef pass, const RHICommandListRef& command) {
    prepare_descriptor_set(pass);

    RDGPassContext context = {
        .command = command,
        .execution = this,
        .descriptors = pass_descriptors_,
        .frame_slot = frame_slot_
    };
    context.pass_index[0] = pass->pass_index_[0];
    context.pass_index[1] = pass->pass_index_[1];
    context.pass_index[2] = pass->pass_index_[2];

    if (pass->execute_) {
        pass->execute_(context);
    }
}

void RDGExecution::execute_pass(RDGRayTracingPassNodeRef pass, const RHICommandListRef& command) {
    prepare_descriptor_set(pass);

    RDGPassContext context = {
        .command = command,
        .execution = this,
        .descriptors = pass_descriptors_,
        .frame_slot = frame_slot_
    };
    context.pass_index[0] = pass->pass_index_[0];
    context.pass_index[1] = pass->pass_index_[1];
    context.pass_index[2] = pass->pass_index_[2];

    if (pass->execute_) {
        pass->execute_(context);
    }
}

void RDGExecution::execute_pass(RDGPresentPassNodeRef pass, const RHICommandListRef& command) {
    RDGTextureNodeRef present_texture = nullptr;
    RDGTextureNodeRef texture = nullptr;
    TextureSubresourceLayers subresource = {};

    auto edges = pass->InEdges<RDGTextureEdge>();
    if (edges.size() >= 2) {
        if (edges[0]->as_present) {
            present_texture = edges[0]->From<RDGTextureNode>();
            texture = edges[1]->From<RDGTextureNode>();
            subresource = edges[1]->subresource_layer.is_default() ?
                resolve(texture)->get_default_subresource_layers() : edges[1]->subresource_layer;
        } else {
            present_texture = edges[1]->From<RDGTextureNode>();
            texture = edges[0]->From<RDGTextureNode>();
            subresource = edges[0]->subresource_layer.is_default() ?
                resolve(texture)->get_default_subresource_layers() : edges[0]->subresource_layer;
        }
    }

    if (present_texture && texture) {
        command->copy_texture(resolve(texture), subresource, resolve(present_texture), {TEXTURE_ASPECT_COLOR, 0, 0, 1});
    }
}

void RDGExecution::execute_pass(RDGCopyPassNodeRef pass, const RHICommandListRef& command) {
    RDGTextureNodeRef from = nullptr;
    RDGTextureNodeRef to = nullptr;
    TextureSubresourceLayers from_subresource = {};
    TextureSubresourceLayers to_subresource = {};

    pass->for_each_texture([&](RDGTextureEdgeRef edge, RDGTextureNodeRef texture) {
        if (edge->as_transfer_src) {
            from = texture;
            from_subresource = edge->subresource_layer;
        } else if (edge->as_transfer_dst) {
            to = texture;
            to_subresource = edge->subresource_layer;
        }
    });

    if (pass->execute_) {
        pass->execute_({command, this, pass_descriptors_, frame_slot_});
    } else if (from && to) {
        command->copy_texture(resolve(from), from_subresource, resolve(to), to_subresource);
        if (pass->generate_mip_) command->generate_mips(resolve(to));
    }
}

RHITextureRef RDGExecution::resolve(RDGTextureHandle handle) {
    auto* node = dynamic_cast<RDGTextureNode*>(builder_.graph_->GetNode(handle.id()));
    if (!node) return nullptr;
    return resolve(node);
}

RHIBufferRef RDGExecution::resolve(RDGBufferHandle handle) {
    auto* node = dynamic_cast<RDGBufferNode*>(builder_.graph_->GetNode(handle.id()));
    if (!node) return nullptr;
    return resolve(node);
}

const RHITextureRef& RDGExecution::bound_texture(RDGTextureNodeRef node) const {
    if (node->imported_texture_) return node->imported_texture_;
    return textures_[node->ID()].resource;
}

const RHIBufferRef& RDGExecution::bound_buffer(RDGBufferNodeRef node) const {
    if (node->imported_buffer_) return node->imported_buffer_;
    return buffers_[node->ID()].resource;
}

RHITextureRef RDGExecution::resolve(RDGTextureNodeRef node) {
    if (node->is_imported()) {
        const auto& resource = bound_texture(node);
        profile_resource(node, resource);
        return resource;
    }
    auto& allocation = textures_[node->ID()];
    if (!allocation.resource) {
        const auto backend = EngineContext::rhi();
        if (pool_) {
            auto pooled = pool_->textures.allocate(node->info_);
            allocation = {std::move(pooled.texture), pooled.state, true};
        } else {
            auto info = node->info_;
            if (info.mip_levels == 0) info.mip_levels = info.extent.mip_size();
            allocation.resource = backend->create_texture(info);
        }
        if (allocation.resource) backend->set_name(allocation.resource, node->name());
    }
    profile_resource(node, allocation.resource);
    return allocation.resource;
}

RHIBufferRef RDGExecution::resolve(RDGBufferNodeRef node) {
    if (node->is_imported()) {
        const auto& resource = bound_buffer(node);
        profile_resource(node, resource);
        return resource;
    }
    auto& allocation = buffers_[node->ID()];
    if (!allocation.resource) {
        const auto backend = EngineContext::rhi();
        if (pool_) {
            auto pooled = pool_->buffers.allocate(node->info_);
            allocation = {std::move(pooled.buffer), pooled.state};
        } else {
            allocation.resource = backend->create_buffer(node->info_);
        }
        if (allocation.resource) backend->set_name(allocation.resource, node->name());
    }
    profile_resource(node, allocation.resource);
    return allocation.resource;
}

RHITextureViewRef RDGExecution::acquire_view(const RHITextureViewInfo& info) {
    if (!pool_) return EngineContext::rhi()->create_texture_view(info);
    auto view = pool_->texture_views.allocate(info).texture_view;
    if (view) pass_views_.push_back(view);
    return view;
}

RHIDescriptorSetRef RDGExecution::acquire_descriptor(const RHIRootSignatureRef& root, uint32_t set) {
    if (!pool_) return root->create_descriptor_set(set);
    auto descriptor = pool_->descriptor_sets[frame_slot_].allocate(root, set).descriptor;
    if (descriptor) descriptor_leases_.push_back({descriptor, root, set});
    return descriptor;
}

void RDGExecution::recycle_submitted() {
    if (!pool_ || !prepared_) return;
    prepared_ = false;
    for (const auto& [id, info] : reusable_textures_) {
        auto& allocation = textures_[id];
        pool_->textures.release({std::move(allocation.resource), allocation.state}, info);
    }
    for (auto& allocation : buffers_) {
        if (allocation.reusable) pool_->buffers.release({std::move(allocation.resource), allocation.state});
    }
    for (auto& lease : descriptor_leases_) {
        pool_->descriptor_sets[frame_slot_].release({std::move(lease.descriptor)}, lease.root, lease.set);
    }
    descriptor_leases_.clear();
    pool_ = nullptr;
}
