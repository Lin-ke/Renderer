#include "test/test_assertions.h"
#include "test/test_utils.h"
#include "engine/function/render/graph/rdg_builder.h"
#include "engine/main/engine_context.h"
#include <array>
#include <cstring>

namespace {
using Pixel = std::array<uint8_t, 4>;
constexpr Pixel black{0, 0, 0, 255}, red{255, 0, 0, 255}, green{0, 255, 0, 255};
}

TEST_CASE("GPU count controls indexed indirect draws with padded arguments", "[rhi][rdg][dx12]") {
    test_utils::TestContext::reset();
    {
        auto backend = EngineContext::rhi(); backend->check_debug_messages();
        const auto shader = [&](const char* source, ShaderFrequency frequency, const char* profile) {
            return backend->create_shader({.frequency = frequency, .code = backend->compile_shader(source,"main",profile)});
        };
        auto dispatch_shader = shader(R"(
            RWByteAddressBuffer args : register(u0);
            [numthreads(1,1,1)] void main(uint3 id : SV_DispatchThreadID) { args.Store3(16,uint3(1,1,1)); }
            )",SHADER_FREQUENCY_COMPUTE,"cs_5_0");
        auto compute = shader(R"(
            cbuffer Config : register(b0) { uint requested_count; };
            RWByteAddressBuffer args : register(u0);
            RWByteAddressBuffer count : register(u1);
            [numthreads(1,1,1)] void main(uint3 id : SV_DispatchThreadID) {
                args.Store4(16,uint4(6,1,0,0)); args.Store(32,0);
                args.Store4(40,uint4(6,1,6,0)); args.Store(56,0);
                count.Store(4,requested_count);
            })",SHADER_FREQUENCY_COMPUTE,"cs_5_0");
        auto vertex = shader(R"(
            struct Output { float4 position : SV_Position; float4 color : COLOR; };
            Output main(uint id : SV_VertexID) {
                float2 p[8] = {float2(-1,-1),float2(0,-1),float2(0,1),float2(-1,1),
                    float2(0,-1),float2(1,-1),float2(1,1),float2(0,1)};
                Output o; o.position = float4(p[id],0,1);
                o.color = id < 4 ? float4(1,0,0,1) : float4(0,1,0,1); return o;
            })",SHADER_FREQUENCY_VERTEX,"vs_5_0");
        auto fragment = shader("float4 main(float4 p : SV_Position, float4 c : COLOR) : SV_Target { return c; }",
            SHADER_FREQUENCY_FRAGMENT,"ps_5_0");
        REQUIRE((dispatch_shader && compute && vertex && fragment));
        RHIRootSignatureInfo compute_layout, raster_layout, dispatch_layout;
        compute_layout.add_entry_from_reflect(compute);
        dispatch_layout.add_entry_from_reflect(dispatch_shader);
        auto compute_root = backend->create_root_signature(compute_layout);
        auto dispatch_root = backend->create_root_signature(dispatch_layout);
        auto raster_root = backend->create_root_signature(raster_layout);
        REQUIRE((dispatch_root && compute_root && raster_root));
        auto generate = backend->create_compute_pipeline({.compute_shader = compute,.root_signature = compute_root});
        auto dispatch_pipeline = backend->create_compute_pipeline({.compute_shader = dispatch_shader,.root_signature = dispatch_root});
        RHIGraphicsPipelineInfo raster_info{};
        raster_info.vertex_shader = vertex; raster_info.fragment_shader = fragment; raster_info.root_signature = raster_root;
        raster_info.rasterizer_state.cull_mode = CULL_MODE_NONE;
        raster_info.depth_stencil_state.enable_depth_test = false; raster_info.depth_stencil_state.enable_depth_write = false;
        raster_info.color_attachment_formats[0] = FORMAT_R8G8B8A8_UNORM;
        auto raster = backend->create_graphics_pipeline(raster_info);
        REQUIRE((dispatch_pipeline && generate && raster));
        const std::array<uint32_t,12> index_data{0,1,2,0,2,3,4,5,6,4,6,7};
        auto indices = backend->create_static_buffer({.size = sizeof(index_data),.stride = 4,
            .type = RESOURCE_TYPE_INDEX_BUFFER},index_data.data());
        auto config = backend->create_buffer({.size = 16,.memory_usage = MEMORY_USAGE_CPU_TO_GPU,.type = RESOURCE_TYPE_UNIFORM_BUFFER});
        REQUIRE((indices && config));
        struct Scenario { uint32_t count, maximum, visible; };
        for (bool bypass : {true,false}) for (const auto scenario : {Scenario{0,2,0},Scenario{1,2,1},Scenario{2,2,2},Scenario{100,1,1}}) {
            CAPTURE(bypass,scenario.count,scenario.maximum);
            auto* mapped = config->map(); REQUIRE(mapped);
            std::memcpy(mapped,&scenario.count,sizeof(scenario.count)); config->unmap();
            auto output = backend->create_texture({.format = FORMAT_R8G8B8A8_UNORM,.extent = {64,32,1},
                .type = RESOURCE_TYPE_TEXTURE | RESOURCE_TYPE_RENDER_TARGET});
            REQUIRE(output);
            const auto pool = backend->create_command_pool({backend->get_queue({QUEUE_TYPE_GRAPHICS,0})});
            auto commands = pool->create_command_list(bypass);
            RDGBuilder graph;
            const auto target = graph.create_texture("Target").import(output,RESOURCE_STATE_COMMON).finish();
            const auto ib = graph.create_buffer("Index").import(indices,RESOURCE_STATE_COMMON).finish();
            const auto constants = graph.create_buffer("Config").import(config,RESOURCE_STATE_COMMON).finish();
            const auto args = graph.create_buffer("Args").size(64).allow_read_write().allow_indirect().finish();
            const auto count = graph.create_buffer("Count").size(12).allow_read_write().allow_indirect().finish();
            const auto dispatch = graph.create_buffer("DispatchArgs").size(28).allow_read_write().allow_indirect().finish();
            graph.create_compute_pass("GenerateDispatch").root_signature(dispatch_root).read_write(0,0,0,dispatch)
                .execute([dispatch_pipeline](RDGPassContext ctx) {
                    ctx.command->set_compute_pipeline(dispatch_pipeline); ctx.command->bind_descriptor_set(ctx.descriptors[0],0);
                    ctx.command->dispatch(1,1,1);
                }).finish();
            graph.create_compute_pass("GenerateDraws").root_signature(compute_root).read(0,0,0,constants)
                .indirect_read(dispatch)
                .read_write(0,0,0,args).read_write(0,1,0,count)
                .execute([generate,dispatch](RDGPassContext ctx) {
                    ctx.command->set_compute_pipeline(generate); ctx.command->bind_descriptor_set(ctx.descriptors[0],0);
                    ctx.command->dispatch_indirect(ctx.execution->resolve(dispatch),16);
                }).finish();
            graph.create_render_pass("CountedIndexedDraw").root_signature(raster_root).indirect_read(args).indirect_read(count).index_read(ib)
                .color(0,target,ATTACHMENT_LOAD_OP_CLEAR,ATTACHMENT_STORE_OP_STORE,{0,0,0,1})
                .execute([raster,args,count,ib,maximum = scenario.maximum](RDGPassContext ctx) {
                    ctx.command->set_graphics_pipeline(raster); ctx.command->set_viewport({0,0},{64,32}); ctx.command->set_scissor({0,0},{64,32});
                    ctx.command->bind_index_buffer(ctx.execution->resolve(ib),0);
                    ctx.command->draw_indexed_indirect({.arguments = ctx.execution->resolve(args),.offset = 16,.max_draw_count = maximum,
                        .stride = 24,.count_buffer = ctx.execution->resolve(count),.count_offset = 4});
                }).finish();
            REQUIRE(graph.compile());
            commands->begin_command(); REQUIRE(graph.execute_compiled(commands,0)); commands->end_command(); commands->execute();
            std::vector<uint8_t> pixels(64*32*4);
            REQUIRE(backend->create_command_context(nullptr)->read_texture(output,pixels.data(),static_cast<uint32_t>(pixels.size())));
            CHECK(test_utils::image_matches(pixels,64,[&](uint32_t x,auto) {
                return x < 32 ? (scenario.visible ? red : black) : (scenario.visible > 1 ? green : black);
            }));
        }
        CHECK_FALSE(backend->check_debug_messages("counted indexed indirect arguments, offsets and stride"));
    }
    test_utils::TestContext::reset();
}
