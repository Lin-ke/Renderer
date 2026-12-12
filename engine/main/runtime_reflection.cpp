#include "engine/main/runtime_reflection.h"
#include "engine/core/reflect/remote_inspector.h"
#include "engine/main/engine_context.h"
#include "engine/main/runtime_render_capture.h"
#include "engine/function/asset/asset_manager.h"
#include "engine/function/framework/world.h"

namespace reflect {

template <> struct Reflection<EngineContext> {
    static constexpr std::string_view name = "EngineContext";
    static constexpr auto properties = std::tuple{
        readonly("tick", [](const EngineContext&) { return EngineContext::get_current_tick(); }, Metric{}),
        readonly("delta_time", [](const EngineContext&) { return EngineContext::get_delta_time(); }, Metric{}, Unit{"s"}),
        readonly("frame_index", [](const EngineContext&) { return EngineContext::current_frame_index(); }, ThreadSafe{})
    };
};

template <> struct Reflection<RenderSystem::FrameStats> {
    static constexpr std::string_view name = "FrameStats";
    static constexpr auto properties = std::tuple{
        prop("frame_id", &RenderSystem::FrameStats::frame_id),
        prop("visible_batches", &RenderSystem::FrameStats::visible_batches, Metric{}, Category{"Culling"}, Desc{"CPU path only"}),
        prop("gpu_ms", &RenderSystem::FrameStats::gpu_ms, Metric{}, Category{"Timing"}, Unit{"ms"}),
        prop("device_ms", &RenderSystem::FrameStats::device_ms, Metric{}, Category{"Timing"}, Unit{"ms"})
    };
};

template <> struct Reflection<render::BloomSettings> {
    static constexpr std::string_view name = "BloomSettings";
    static constexpr auto properties = std::tuple{
        prop("enabled", &render::BloomSettings::enabled, Toggle{}, Category{"PostProcess"}),
        prop("threshold", &render::BloomSettings::threshold, Range{0.0, 1.0}, Category{"PostProcess"}),
        prop("intensity", &render::BloomSettings::intensity, Range{0.0, 2.0}, Category{"PostProcess"})
    };
};

template <> struct Reflection<RenderSystem> {
    static constexpr std::string_view name = "RenderSystem";
    static constexpr auto properties = std::tuple{
        readonly("pvs_rejected", &RenderSystem::last_pvs_rejected, Metric{}, Category{"Culling"},
            Desc{"DrawBatch count rejected during the latest CPU render packet extraction"}),
        readonly("frame_stats", &RenderSystem::get_frame_stats, ThreadSafe{}, Category{"Timing"},
            Desc{"Latest GPU-completed frame; may lag the sampled main-thread frame"}),
        readonly("cluster_supported", &RenderSystem::supports_cluster_raster, Category{"Culling"}),
        prop("wireframe", &RenderSystem::wireframe_mode_, Toggle{}, Category{"Debug"}),
        prop("temporal_aa", &RenderSystem::temporal_aa_enabled_, Toggle{}, Category{"PostProcess"}),
        prop("hdr_sharpening", &RenderSystem::hdr_sharpening_enabled_, Toggle{}, Category{"PostProcess"}),
        prop("ambient_occlusion_strength", &RenderSystem::ambient_occlusion_strength_, Range{0.0, 1.0}, Category{"Lighting"}),
        prop("display_exposure_ev", &RenderSystem::display_exposure_ev_, Unit{"EV"}, Category{"PostProcess"}),
        prop("bloom", &RenderSystem::bloom_settings_, Category{"PostProcess"})
    };
};

template <> struct Reflection<Entity> {
    static constexpr std::string_view name = "Entity";
    static constexpr auto properties = std::tuple{
        readonly("name", &Entity::get_name),
        readonly("children", &Entity::get_children),
        readonly("components", &Entity::get_components)
    };
};

template <> struct Reflection<Scene> {
    static constexpr std::string_view name = "Scene";
    static constexpr auto properties = std::tuple{
        readonly("path", &Scene::get_virtual_path),
        readonly("root_entity_count", [](const Scene& scene) { return scene.entities_.size(); }, Metric{}),
        prop("entities", &Scene::entities_)
    };
};

template <> struct Reflection<World> {
    static constexpr std::string_view name = "World";
    static constexpr auto properties = std::tuple{
        readonly("scene", &World::get_active_scene)
    };
};

template <> struct Reflection<AssetManager> {
    static constexpr std::string_view name = "AssetManager";
    static constexpr auto properties = std::tuple{
        readonly("uses_game_pack", &AssetManager::uses_game_pack)
    };
};

} // namespace reflect

std::unique_ptr<RemoteInspector> create_runtime_inspector(EngineContext& engine) {
    auto inspector = std::make_unique<RemoteInspector>();
    auto& registry = inspector->registry();
    registry.bind("engine", &engine);
    registry.bind("render", EngineContext::render_system());
    registry.bind("world", EngineContext::world());
    registry.bind("asset", EngineContext::asset());
    install_runtime_render_capture(*inspector);
    if (!inspector->start()) return nullptr;
    return inspector;
}
