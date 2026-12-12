#include "engine/function/render/render_pass/cubemap_capture.h"
#include "engine/function/render/graph/rdg_builder.h"
#include "engine/function/render/rhi/rhi_command_list.h"
#include "engine/main/engine_context.h"

namespace render {

bool execute_cubemap_capture(RDGBuilder& graph, const RHIQueueRef& queue) {
    const auto commands = std::make_shared<RHICommandList>(CommandListInfo{});
    if (!graph.compile() || !graph.prepare_pipeline(0, [&](uint32_t) { return commands; })) return false;

    const auto backend = EngineContext::rhi();
    const auto pool = backend->create_command_pool({queue});
    const auto context = pool ? backend->create_command_context(pool) : nullptr;
    const auto fence = backend->create_fence(false);
    if (!context || !fence) return false;
    context->set_explicit_barriers(true);
    context->begin_command();
    commands->replay(context);
    context->end_command();
    const std::array contexts{context};
    if (!queue->submit(contexts, fence)) return false;
    fence->wait();
    return true;
}

} // namespace render
