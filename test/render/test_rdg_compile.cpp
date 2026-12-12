#include "test/test_assertions.h"
#include "test/test_utils.h"
#include "engine/main/engine_context.h"
#include "engine/function/render/graph/rdg_builder.h"
#include "engine/function/render/graph/rdg_pool.h"

namespace {
RDGTextureHandle texture(RDGBuilder& graph, const std::string& name) {
    return graph.create_texture(name).extent({13,7,1}).format(FORMAT_R8G8B8A8_UNORM).allow_render_target().finish();
}
RHICommandListRef commands(bool bypass = true) {
    auto backend = EngineContext::rhi();
    auto pool = backend->create_command_pool({backend->get_queue({QUEUE_TYPE_GRAPHICS,0})});
    return pool->create_command_list(bypass);
}
}

TEST_CASE("RDG buffer pool preserves the stride of reused vertex streams", "[rdg][rdg_compile][dx12]") {
    test_utils::TestContext::reset();
    RDGBufferPool pool;
    const RHIBufferInfo ranges{.size = 256, .stride = 2 * sizeof(uint32_t),
        .type = RESOURCE_TYPE_BUFFER | RESOURCE_TYPE_RW_BUFFER | RESOURCE_TYPE_VERTEX_BUFFER};
    auto instance_ids = ranges;
    instance_ids.stride = sizeof(uint32_t);
    const auto range_stream = pool.allocate(ranges);
    REQUIRE(range_stream.buffer);
    pool.release(range_stream);

    const auto id_stream = pool.allocate(instance_ids);
    REQUIRE(id_stream.buffer);
    CHECK(id_stream.buffer != range_stream.buffer);
    CHECK(id_stream.buffer->get_info().stride == instance_ids.stride);
    CHECK(pool.allocate(ranges).buffer == range_stream.buffer);
    pool.clear();
    test_utils::TestContext::reset();
}

TEST_CASE("Device RDG pool waits for completion before lending CPU-visible buffers", "[rdg][rdg_compile][dx12]") {
    test_utils::TestContext::reset();
    {
        RDGResourcePool pool;
        const RHIBufferInfo info{.size = 256, .memory_usage = MEMORY_USAGE_CPU_TO_GPU, .type = RESOURCE_TYPE_BUFFER};
        pool.begin_frame(1, std::nullopt);
        const auto in_flight = pool.buffers.allocate(info);
        REQUIRE(in_flight.buffer);
        pool.buffers.release(in_flight);

        pool.begin_frame(2, std::nullopt);
        const auto next = pool.buffers.allocate(info);
        REQUIRE(next.buffer);
        CHECK(next.buffer != in_flight.buffer);

        pool.begin_frame(3, 1);
        CHECK(pool.buffers.allocate(info).buffer == in_flight.buffer);
        pool.clear();
    }
    test_utils::TestContext::reset();
}

TEST_CASE("Device RDG pool reuses submitted textures and expires idle allocations", "[rdg][rdg_compile][dx12]") {
    test_utils::TestContext::reset();
    {
        auto backend = EngineContext::rhi();
        const auto queue = backend->get_queue({QUEUE_TYPE_GRAPHICS, 0});
        const auto command_pool = backend->create_command_pool({queue});
        const auto fence = backend->create_fence(false);
        REQUIRE(command_pool);
        REQUIRE(fence);
        RDGResourcePool pool(2);
        pool.begin_frame(1, std::nullopt);

        const auto build = [](RDGBuilder& graph, RHITextureRef& allocation) {
            const auto output = texture(graph, "Temporary");
            graph.create_render_pass("Clear")
                .color(0, output, ATTACHMENT_LOAD_OP_CLEAR, ATTACHMENT_STORE_OP_STORE, {0, 1, 0, 1})
                .never_cull()
                .execute([&allocation, output](RDGPassContext context) {
                    allocation = context.execution->resolve(output);
                }).finish();
            REQUIRE(graph.compile());
        };
        const auto prepare = [](RDGExecution& execution) {
            const auto recorded = std::make_shared<RHICommandList>(CommandListInfo{});
            REQUIRE(execution.prepare_pipeline([&](uint32_t) { return recorded; }));
            return recorded;
        };
        const auto submit = [&](const RHICommandListRef& recorded, RDGExecution& execution) {
            const auto context = backend->create_command_context(command_pool);
            REQUIRE(context);
            context->set_explicit_barriers(true);
            context->begin_command();
            recorded->replay(context);
            context->end_command();
            REQUIRE(queue->submit(std::array{context}, fence));
            execution.recycle_submitted();
        };

        RHITextureRef first_texture;
        RDGBuilder first_graph;
        build(first_graph, first_texture);
        RDGExecution first(first_graph, 0, &pool);
        const auto first_recorded = prepare(first);

        RHITextureRef unsubmitted_texture;
        RDGBuilder unsubmitted_graph;
        build(unsubmitted_graph, unsubmitted_texture);
        {
            RDGExecution unsubmitted(unsubmitted_graph, 0, &pool);
            prepare(unsubmitted);
            REQUIRE(first_texture);
            REQUIRE(unsubmitted_texture);
            CHECK(first_texture != unsubmitted_texture);
            CHECK(pool.textures.pooled_size() == 0);
        }
        submit(first_recorded, first);

        RHITextureRef reused_texture;
        RDGBuilder reuse_graph;
        build(reuse_graph, reused_texture);
        RDGExecution reuse(reuse_graph, 0, &pool);
        submit(prepare(reuse), reuse);
        CHECK(reused_texture == first_texture);
        CHECK(pool.textures.pooled_size() == 1);

        fence->wait();
        pool.begin_frame(3, std::nullopt);
        CHECK(pool.textures.pooled_size() == 1);
        pool.begin_frame(4, 1);
        CHECK(pool.textures.pooled_size() == 0);
        CHECK(pool.texture_views.pooled_size() == 0);
        pool.clear();
    }
    test_utils::TestContext::reset();
}

TEST_CASE("Compiled RDG binds an external texture before recording", "[rdg][rdg_compile]") {
    test_utils::TestContext::reset();
    {
        auto backend = EngineContext::rhi();
        const RHITextureInfo info{
            .format = FORMAT_R8G8B8A8_UNORM,
            .extent = {13, 7, 1},
            .type = RESOURCE_TYPE_TEXTURE | RESOURCE_TYPE_RENDER_TARGET
        };
        auto target = backend->create_texture(info);
        REQUIRE(target);

        RDGBuilder graph;
        auto external = graph.create_texture("External").import(target->get_info(), RESOURCE_STATE_UNDEFINED).finish();
        unsigned recorded_slot = UINT32_MAX;
        graph.create_render_pass("Clear")
            .color(0, external, ATTACHMENT_LOAD_OP_CLEAR, ATTACHMENT_STORE_OP_STORE, {0, 1, 0, 1})
            .execute([&](RDGPassContext context) { recorded_slot = context.frame_slot; })
            .finish();
        REQUIRE(graph.compile());
        auto command = commands();
        RDGExecution execution(graph, 1);
        REQUIRE(execution.bind_external_texture(external, target));
        command->begin_command();
        REQUIRE(execution.prepare_pipeline([&](uint32_t) { return command; }, false));
        command->end_command();
        command->execute();
        REQUIRE(recorded_slot == 1);

        std::vector<uint8_t> pixels(13 * 7 * 4);
        auto readback = backend->create_command_context(nullptr);
        REQUIRE(readback->read_texture(target, pixels.data(), static_cast<uint32_t>(pixels.size())));
        CHECK(pixels[0] == 0);
        CHECK(pixels[1] == 255);
        CHECK(pixels[2] == 0);
    }
    test_utils::TestContext::reset();
}

TEST_CASE("RDG reuses the stored result of a render pass with an imported output", "[rdg][rdg_compile][dx12]") {
    test_utils::TestContext::reset();
    {
        auto backend = EngineContext::rhi();
        const auto target = backend->create_texture({
            .format = FORMAT_R8G8B8A8_UNORM,
            .extent = {13, 7, 1},
            .type = RESOURCE_TYPE_TEXTURE | RESOURCE_TYPE_RENDER_TARGET
        });
        REQUIRE(target);

        for (bool reuse : {false, true}) {
            RDGBuilder graph;
            const auto external = graph.create_texture("Cached Output").import(
                target->get_info(), RESOURCE_STATE_COMMON).finish();
            const Color4 clear = reuse ? Color4{1, 0, 0, 1} : Color4{0, 1, 0, 1};
            bool recorded = false;
            const auto pass = graph.create_render_pass("Produce Cached Output")
                .color(0, external, ATTACHMENT_LOAD_OP_CLEAR, ATTACHMENT_STORE_OP_STORE, clear)
                .execute([&](RDGPassContext) { recorded = true; })
                .finish();
            REQUIRE(graph.set_texture_final_state(external, RESOURCE_STATE_COMMON));
            REQUIRE(graph.compile());
            RDGExecution execution(graph, 0);
            REQUIRE(execution.bind_external_texture(external, target));
            if (reuse) REQUIRE(execution.reuse_imported_outputs(pass));
            auto command = commands();
            command->begin_command();
            REQUIRE(execution.prepare_pipeline([&](uint32_t) { return command; }, false));
            command->end_command();
            command->execute();
            CHECK(recorded == !reuse);
        }

        std::vector<uint8_t> pixels(13 * 7 * 4);
        auto readback = backend->create_command_context(nullptr);
        REQUIRE(readback->read_texture(target, pixels.data(), static_cast<uint32_t>(pixels.size())));
        CHECK(pixels[0] == 0);
        CHECK(pixels[1] == 255);
        CHECK(pixels[2] == 0);
    }
    test_utils::TestContext::reset();
}

TEST_CASE("RDG reordered copy chain preserves GPU output and last use", "[rdg][rdg_compile][dx12]") {
    test_utils::TestContext::reset();
    auto backend = EngineContext::rhi(); backend->check_debug_messages();
    auto output = backend->create_texture({.format = FORMAT_R8G8B8A8_UNORM, .extent = {13,7,1}, .type = RESOURCE_TYPE_TEXTURE | RESOURCE_TYPE_RENDER_TARGET}); REQUIRE(output);
    for (bool bypass : {true,false}) {
        auto command = commands(bypass); command->begin_command();
        RDGBuilder graph;
        auto src = texture(graph,"Source"), intermediate = texture(graph,"Intermediate"), dead = texture(graph,"Dead");
        auto dst = graph.create_texture("External").import(output,RESOURCE_STATE_UNDEFINED).finish();
        graph.create_copy_pass("FirstCopy").from(src).to(intermediate);
        graph.create_copy_pass("FinalCopy").from(intermediate).to(dst);
        graph.create_render_pass("ClearProducer").color(0,src,ATTACHMENT_LOAD_OP_CLEAR,ATTACHMENT_STORE_OP_STORE,{0.25f,0.5f,0.75f,1});
        graph.create_render_pass("DeadClear").color(0,dead,ATTACHMENT_LOAD_OP_CLEAR,ATTACHMENT_STORE_OP_STORE);
        REQUIRE(graph.execute(command)); command->end_command(); command->execute();
        std::vector<uint8_t> pixels(13*7*4);
        REQUIRE(backend->create_command_context(nullptr)->read_texture(output,pixels.data(),uint32_t(pixels.size())));
        CHECK(test_utils::image_matches(pixels, 13, [](auto, auto) { return std::array<uint8_t,4>{64,128,191,255}; }));
        REQUIRE_FALSE(backend->check_debug_messages("RDG reordered copies"));
    }
    test_utils::TestContext::reset();
}

TEST_CASE("RDG exported resources survive execution without pool reuse", "[rdg][rdg_compile][dx12]") {
    test_utils::TestContext::reset();
    auto backend = EngineContext::rhi(); backend->check_debug_messages();
    RHITextureRef outputs[2];
    for (int i = 0; i < 2; ++i) {
        auto command = commands(); command->begin_command();
        RDGBuilder graph;
        auto color = texture(graph,"Export");
        graph.create_render_pass("WriteExport").color(0,color,ATTACHMENT_LOAD_OP_CLEAR,ATTACHMENT_STORE_OP_STORE,
            i == 0 ? Color4{1,0,0,1} : Color4{0,1,0,1});
        REQUIRE(graph.extract_texture(color,outputs[i]));
        REQUIRE(graph.execute(command)); command->end_command(); command->execute();
        REQUIRE(outputs[i]);
    }
    REQUIRE(outputs[0].get() != outputs[1].get());
    for (int i = 0; i < 2; ++i) {
        std::vector<uint8_t> pixels(13*7*4);
        REQUIRE(backend->create_command_context(nullptr)->read_texture(outputs[i],pixels.data(),uint32_t(pixels.size())));
        CHECK(test_utils::image_matches(pixels, 13, [i](auto, auto) { return std::array<uint8_t,4>{uint8_t(i == 0 ? 255 : 0),uint8_t(i == 0 ? 0 : 255),0,255}; }));
    }
    REQUIRE_FALSE(backend->check_debug_messages("RDG exports"));
    test_utils::TestContext::reset();
}

TEST_CASE("RDG frame preparation rejects undeclared GPU access", "[rdg][rdg_compile][dx12]") {
    test_utils::TestContext::reset();
    auto buffer = EngineContext::rhi()->create_buffer({.size = 16, .type = RESOURCE_TYPE_VERTEX_BUFFER});
    REQUIRE(buffer);
    auto* renderer = EngineContext::render_system();
    auto packet = renderer->make_render_packet(nullptr, nullptr, 0);
    packet.camera = RenderCamera{};
    packet.depth_prepass = packet.pbr = packet.npr = packet.bloom.enabled = false;
    packet.ui.reset();
    renderer->set_custom_rdg_build_func([buffer](RDGBuilder& graph, const RenderPacket&) {
        graph.create_render_pass("UndeclaredVertexInput")
            .color(0, graph.get_texture("BackBuffer"), ATTACHMENT_LOAD_OP_LOAD, ATTACHMENT_STORE_OP_STORE)
            .execute([buffer](RDGPassContext context) {
                context.command->bind_vertex_buffer(buffer);
            }).finish();
    });
    auto frame = renderer->build_frame(packet);
    renderer->clear_custom_rdg_build_func();
    REQUIRE(frame);
    CHECK_FALSE(renderer->execute_frame(std::move(*frame)));
    test_utils::TestContext::reset();
}

TEST_CASE("RDG validates partial texture reads with repeated declarations", "[rdg][rdg_compile][dx12]") {
    test_utils::TestContext::reset();
    auto backend = EngineContext::rhi();
    auto source = backend->create_texture({
        .format = FORMAT_R8G8B8A8_UNORM,
        .extent = {4, 4, 1},
        .mip_levels = 3,
        .type = RESOURCE_TYPE_TEXTURE
    });
    REQUIRE(source);
    RHIRootSignatureInfo layout;
    layout.add_entry({.frequency = SHADER_FREQUENCY_FRAGMENT, .type = RESOURCE_TYPE_TEXTURE});
    auto root = backend->create_root_signature(layout);
    REQUIRE(root);

    for (const uint32_t mip_count : {2u, 3u}) {
        CAPTURE(mip_count);
        auto view = backend->create_texture_view({
            .texture = source,
            .view_type = VIEW_TYPE_2D,
            .subresource = {TEXTURE_ASPECT_COLOR, 0, mip_count, 0, 1}
        });
        REQUIRE(view);
        auto descriptors = root->create_descriptor_set(0);
        REQUIRE(descriptors);
        descriptors->update_descriptor({.binding = 0, .resource_type = RESOURCE_TYPE_TEXTURE, .texture_view = view});

        RDGBuilder graph;
        auto imported = graph.create_texture("Input").import(source, RESOURCE_STATE_SHADER_RESOURCE).finish();
        auto alias = graph.create_texture("InputAlias").import(source, RESOURCE_STATE_SHADER_RESOURCE).finish();
        graph.create_render_pass("SampleMips")
            .color(0, texture(graph, "Output"), ATTACHMENT_LOAD_OP_CLEAR, ATTACHMENT_STORE_OP_STORE)
            .sample(imported, {TEXTURE_ASPECT_COLOR, 0, 1, 0, 1})
            .sample(alias, {TEXTURE_ASPECT_COLOR, 0, 1, 0, 1})
            .sample(alias, {TEXTURE_ASPECT_COLOR, 1, 1, 0, 1})
            .never_cull()
            .execute([descriptors](RDGPassContext context) {
                context.command->bind_descriptor_set(descriptors, 0);
            })
            .finish();
        REQUIRE(graph.compile());
        auto command = commands(false);
        REQUIRE(command);
        CHECK(graph.prepare_pipeline(0, [&](uint32_t) { return command; }) == (mip_count == 2));
        if (mip_count == 3)
            CHECK(graph.get_compile_info().error.find("used an undeclared resource") != std::string::npos);
    }
    test_utils::TestContext::reset();
}

TEST_CASE("RDG prepares sampled views for a texture bound on Device", "[rdg][rdg_compile][dx12]") {
    test_utils::TestContext::reset();
    auto source = EngineContext::rhi()->create_texture({
        .format = FORMAT_R8G8B8A8_UNORM,
        .extent = {4, 4, 1},
        .mip_levels = 3,
        .type = RESOURCE_TYPE_TEXTURE
    });
    REQUIRE(source);

    RDGBuilder graph;
    auto input = graph.create_texture("LateInput").import(source->get_info(), RESOURCE_STATE_SHADER_RESOURCE).finish();
    auto pass = graph.create_render_pass("SampleLateInput")
        .color(0, texture(graph, "Output"), ATTACHMENT_LOAD_OP_CLEAR, ATTACHMENT_STORE_OP_STORE)
        .never_cull();
    const auto full = pass.sample_view(input);
    const auto repeated = pass.sample_view(input, {TEXTURE_ASPECT_COLOR, 0, 3, 0, 1});
    const auto last_mip = pass.sample_view(input, {TEXTURE_ASPECT_COLOR, 2, 1, 0, 1});
    RHITextureViewRef full_view, repeated_view, last_mip_view;
    pass.execute([&](RDGPassContext context) {
        full_view = context.sampled_view(full);
        repeated_view = context.sampled_view(repeated);
        last_mip_view = context.sampled_view(last_mip);
    }).finish();

    REQUIRE(graph.compile());
    RDGExecution execution(graph, 0);
    REQUIRE(execution.bind_external_texture(input, source));
    auto command = commands(false);
    REQUIRE(command);
    REQUIRE(execution.prepare_pipeline([&](uint32_t) { return command; }));

    REQUIRE(full_view);
    REQUIRE(last_mip_view);
    CHECK(full_view == repeated_view);
    CHECK(full_view->get_info().texture == source);
    CHECK(full_view->get_info().subresource.level_count == 3);
    CHECK(last_mip_view != full_view);
    CHECK(last_mip_view->get_info().subresource.base_mip_level == 2);
    CHECK(last_mip_view->get_info().subresource.level_count == 1);
    test_utils::TestContext::reset();
}
