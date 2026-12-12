#include "engine/function/framework/component/mesh_renderer_component.h"
#include "engine/core/math/math.h"
#include "engine/function/framework/component/transform_component.h"
#include "engine/function/framework/entity.h"
#include "engine/main/engine_context.h"
#include "engine/function/render/render_resource/render_resource_manager.h"
#include "engine/core/log/Log.h"
#include <cmath>
#include <optional>

DEFINE_LOG_TAG(LogMeshRenderer, "MeshRenderer");

MeshRendererComponent::~MeshRendererComponent() {
    if (initialized_) {
        auto render_system = EngineContext::render_system();
        if (render_system && render_system->get_mesh_manager()) {
            render_system->get_mesh_manager()->unregister_mesh_renderer(this);
        }
    }
    release_object_ids();
}

void MeshRendererComponent::on_init() {
    if (model_) {
        uint32_t submesh_count = model_->get_submesh_count();
        if (materials_.size() < submesh_count) {
            materials_.resize(submesh_count);
        }
    }
    allocate_object_ids();
    if (model_) {
        uint32_t submesh_count = model_->get_submesh_count();
        object_infos_.resize(submesh_count);
        for (uint32_t i = 0; i < submesh_count; i++) {
            object_infos_[i] = {};
            object_infos_[i].material_id = 0;
            object_infos_[i].vertex_id = 0;
            object_infos_[i].index_id = 0;
        }
    }
    auto render_system = EngineContext::render_system();
    if (render_system && render_system->get_mesh_manager()) {
        render_system->get_mesh_manager()->register_mesh_renderer(this);
    }
    initialized_ = true;
}

void MeshRendererComponent::on_update(float delta_time) {
    (void)delta_time;
    if (!initialized_ || !model_) return;
    update_object_info();
}

void MeshRendererComponent::allocate_object_ids() {
    if (!EngineContext::render_resource()) return;
    uint32_t submesh_count = model_ ? model_->get_submesh_count() : 0;
    if (submesh_count == 0) return;
    
    object_ids_.resize(submesh_count);
    for (uint32_t i = 0; i < submesh_count; i++) {
        object_ids_[i] = EngineContext::render_resource()->allocate_object_id();
    }
    INFO(LogMeshRenderer, "Allocated {} object IDs", submesh_count);
}

void MeshRendererComponent::release_object_ids() {
    if (!EngineContext::render_resource()) return;
    for (uint32_t id : object_ids_) {
        if (id != 0) {
            EngineContext::render_resource()->release_object_id(id);
        }
    }
    object_ids_.clear();
}

void MeshRendererComponent::update_object_info() {
    if (!get_owner()) return;
    auto transform = get_owner()->get_component<TransformComponent>();
    if (!transform) return;
    Mat4 model_mat = transform->get_world_matrix();
    for (uint32_t i = 0; i < object_infos_.size() && i < object_ids_.size(); i++) {
        object_infos_[i].model = model_mat;
        object_infos_[i].prev_model = prev_model_;
        object_infos_[i].inv_model = model_mat.inverse();
        if (i < materials_.size() && materials_[i]) {
            object_infos_[i].material_id = materials_[i]->get_material_id();
        }
        if (model_ && i < model_->get_submesh_count()) {
            auto mesh = model_->get_mesh(i);
            if (mesh) {
                auto vb = mesh->get_vertex_buffer();
                auto ib = mesh->get_index_buffer();
                if (vb) {
                    object_infos_[i].vertex_id = vb->vertex_id_;
                }
                if (ib) {
                    object_infos_[i].index_id = ib->index_id_;
                }
            }
        }
        if (object_ids_[i] != 0 && EngineContext::render_resource()) {
            EngineContext::render_resource()->set_object_info(object_infos_[i], object_ids_[i]);
        }
    }
    prev_model_ = model_mat;
}

void MeshRendererComponent::set_model(ModelRef model) {
    release_object_ids();
    model_ = model;
    if (model_) {
        uint32_t submesh_count = model_->get_submesh_count();
        materials_.resize(submesh_count);
        if (initialized_) {
            allocate_object_ids();
            object_infos_.resize(submesh_count);
        }
    }
}

void MeshRendererComponent::set_material(MaterialRef material, int32_t index) {
    if (index < 0) {
        for (auto& mat : materials_) {
            mat = material;
        }
    } else if (static_cast<uint32_t>(index) < materials_.size()) {
        materials_[index] = material;
    }
}

MaterialRef MeshRendererComponent::get_material(uint32_t index) const {
    if (index < materials_.size()) {
        return materials_[index];
    }
    return nullptr;
}

namespace {
Frustum local_frustum(const Mat4& local_to_clip) {
    const Vec4 x = local_to_clip.col(0);
    const Vec4 y = local_to_clip.col(1);
    const Vec4 z = local_to_clip.col(2);
    const Vec4 w = local_to_clip.col(3);
    // D3D clip space uses -w <= x,y <= w and 0 <= z <= w.
    return {{w + x, w - x, w + y, w - y, z, w - z}};
}

bool outside_frustum(const BoundingBox& box, const Frustum& frustum) {
    for (const Vec4& plane : frustum.planes) {
        const Vec4 corner(plane.x >= 0 ? box.max.x : box.min.x,
                          plane.y >= 0 ? box.max.y : box.min.y,
                          plane.z >= 0 ? box.max.z : box.min.z, 1.0f);
        const Vec4 products = plane * corner;
        const float magnitude = std::abs(products.x) + std::abs(products.y) + std::abs(products.z) + std::abs(products.w);
        if (products.dot(Vec4::Ones()) < -1e-5f * magnitude) return true;
    }
    return false;
}
} // namespace

bool MeshRendererComponent::is_visible(const render::DrawBatch& batch, const Mat4& view_projection) {
    return is_visible(batch.bounds, batch.model_matrix * view_projection);
}

bool MeshRendererComponent::is_visible(const BoundingBox& bounds, const Mat4& model_to_clip) {
    return !outside_frustum(bounds, local_frustum(model_to_clip));
}

void MeshRendererComponent::collect_draw_batch(std::vector<render::DrawBatch>& batches, const Mat4* view_projection,
    bool cluster_geometry, bool pvs_geometry) {
    if (!model_ || !get_owner()) return;
    auto transform = get_owner()->get_component<TransformComponent>();
    if (!transform) return;
    const Mat4 model_mat = transform->get_world_matrix();
    const Mat4 inv_model = model_mat.inverse();
    std::optional<Frustum> frustum;
    if (view_projection) frustum = local_frustum(model_mat * *view_projection);
    for (uint32_t i = 0; i < model_->get_submesh_count(); i++) {
        auto mesh = model_->get_mesh(i);
        if (!mesh) continue;
        if (frustum && outside_frustum(mesh->get_bounding_box(), *frustum)) continue;
        render::DrawBatch batch;
        if (cluster_geometry) batch.cluster_geometry = mesh->prepare_cluster_geometry();
        if (pvs_geometry && mesh->get_bone_indices().empty())
            batch.pvs_geometry_hash = mesh->visibility_geometry_hash();
        batch.bounds = mesh->get_bounding_box();
        batch.object_id = (i < object_ids_.size()) ? object_ids_[i] : 0;
        auto vb = mesh->get_vertex_buffer();
        auto ib = mesh->get_index_buffer();
        if (vb) {
            batch.vertex_buffer = vb->position_buffer_;
            batch.normal_buffer = vb->normal_buffer_;
            batch.tangent_buffer = vb->tangent_buffer_;
            batch.texcoord_buffer = vb->tex_coord_buffer_;
        }
        if (ib) {
            batch.index_buffer = ib->buffer_;
            batch.index_count = ib->index_num();
        }
        batch.model_matrix = model_mat;
        batch.inv_model_matrix = inv_model;
        if (i < materials_.size() && materials_[i]) {
            batch.material = materials_[i];
        } else if (model_->get_material(i)) {
            batch.material = model_->get_material(i);
        }
        
        batches.push_back(batch);
    }
}

void MeshRendererComponent::collect_acceleration_structure_instance(
    std::vector<RHIAccelerationStructureInstanceInfo>& instances) {
    //####TODO####: Ray tracing support
}

uint32_t MeshRendererComponent::get_submesh_count() const {
    return model_ ? model_->get_submesh_count() : 0;
}

void MeshRendererComponent::register_class() {
    Registry::add<MeshRendererComponent>("MeshRendererComponent");
}

REGISTER_CLASS_IMPL(MeshRendererComponent)
