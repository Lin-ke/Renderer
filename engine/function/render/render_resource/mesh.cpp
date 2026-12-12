#include "engine/function/render/render_resource/mesh.h"
#include "engine/main/engine_context.h"
#include "engine/core/log/Log.h"
#include "engine/function/asset/asset_manager.h"

#include <algorithm>
#include <bit>
#include <cassert>
#include <cmath>
#include <utility>
#include <cereal/archives/binary.hpp>
#include <cereal/archives/json.hpp>
#include <fstream>

DECLARE_LOG_TAG(LogMesh);
DEFINE_LOG_TAG(LogMesh, "Mesh");

CEREAL_REGISTER_TYPE(Mesh)
CEREAL_REGISTER_POLYMORPHIC_RELATION(Asset, Mesh)

Mesh::Mesh(const std::string& name) : name_(name) {
}

Mesh::~Mesh() {
}

void Mesh::on_load() {
    create_gpu_buffers();
}

void Mesh::on_save() {
}

uint64_t Mesh::visibility_geometry_hash() {
    std::scoped_lock lock(cluster_mutex_);
    if (!visibility_hash_) {
        uint64_t hash = 14695981039346656037ull;
        const auto add = [&](uint32_t value) { hash = (hash ^ value) * 1099511628211ull; };
        add(uint32_t(position_.size()));
        add(uint32_t(index_.size()));
        for (const auto& point : position_) {
            add(std::bit_cast<uint32_t>(point.x));
            add(std::bit_cast<uint32_t>(point.y));
            add(std::bit_cast<uint32_t>(point.z));
        }
        for (const auto index : index_) add(index);
        visibility_hash_ = hash ? hash : 1;
    }
    return *visibility_hash_;
}

std::shared_ptr<const render::MeshClusterGeometry> Mesh::prepare_cluster_geometry() {
    std::scoped_lock lock(cluster_mutex_);
    if (!cluster_geometry_ && bone_index_.empty()) cluster_geometry_ = render::build_mesh_clusters(position_, index_);
    if (!cluster_geometry_ || cluster_geometry_->material_vertices) return cluster_geometry_;

    const auto fits_snorm10 = [](Vec3 value) {
        constexpr float limit = 1.00001f;
        return std::abs(value.x) <= limit && std::abs(value.y) <= limit && std::abs(value.z) <= limit;
    };
    const auto pack_snorm10 = [](Vec3 value) {
        const auto field = [](float component) {
            return uint32_t(int32_t(std::round(std::clamp(component, -1.0f, 1.0f) * 511.0f))) & 1023u;
        };
        return field(value.x) | (field(value.y) << 10) | (field(value.z) << 20);
    };
    std::vector<render::ClusterMaterialVertex> vertices;
    vertices.reserve(position_.size());
    for (size_t i = 0; i < position_.size(); ++i) {
        const Vec3 normal = i < normal_.size() ? normal_[i] : Vec3(0, 0, 0);
        const Vec4 tangent = i < tangent_.size() ? tangent_[i] : Vec4(0, 0, 0, 1);
        const float sign = tangent.w;
        if (!fits_snorm10(normal) || !fits_snorm10(tangent.xyz()) || (sign != -1 && sign != 0 && sign != 1)) {
            cluster_geometry_->material_vertices.emplace();
            return cluster_geometry_;
        }
        const auto uv = i < tex_coord_.size() ? tex_coord_[i] : Vec2(0, 0);
        vertices.push_back({pack_snorm10(normal), pack_snorm10(tangent.xyz()) | ((uint32_t(int32_t(sign)) & 3u) << 30), uv});
    }
    cluster_geometry_->material_vertices = std::move(vertices);
    return cluster_geometry_;
}

void Mesh::bake_cluster_geometry() {
    std::scoped_lock lock(cluster_mutex_);
    if (!cluster_geometry_ && bone_index_.empty()) cluster_geometry_ = render::build_mesh_clusters(position_, index_);
    if (!cluster_geometry_ || cluster_geometry_->cluster_lod) return;
    auto lod = render::build_mesh_cluster_lod(*cluster_geometry_);
    if (!lod) return;
    auto baked = std::make_shared<render::MeshClusterGeometry>(*cluster_geometry_);
    baked->cluster_lod = std::move(lod);
    cluster_geometry_ = std::move(baked);
}

void Mesh::reverse_triangle_winding(std::vector<uint32_t>& indices) {
    for (size_t last = 2; last < indices.size(); last += 3) {
        std::swap(indices[last - 2], indices[last]);
    }
}

std::shared_ptr<Mesh> Mesh::Load(const std::string& path) {
    if (!EngineContext::asset()) {
        ERR(LogMesh, "AssetManager not initialized");
        return nullptr;
    }
    return EngineContext::asset()->load_asset<Mesh>(path);
}

std::shared_ptr<Mesh> Mesh::Create(
    const std::vector<Vec3>& positions,
    const std::vector<Vec3>& normals,
    const std::vector<Vec4>& tangents,
    const std::vector<Vec2>& tex_coords,
    const std::vector<uint32_t>& indices,
    const std::string& name) {
    
    auto mesh = std::make_shared<Mesh>(name);
    mesh->set_data(positions, indices, normals, tangents, tex_coords);
    return mesh;
}

void Mesh::set_data(
    const std::vector<Vec3>& positions,
    const std::vector<uint32_t>& indices,
    const std::vector<Vec3>& normals,
    const std::vector<Vec4>& tangents,
    const std::vector<Vec2>& tex_coords,
    const std::vector<Vec3>& colors) {
    
    {
        std::scoped_lock lock(cluster_mutex_);
        cluster_geometry_.reset();
        visibility_hash_.reset();
        position_ = positions;
        normal_ = normals;
        tangent_ = tangents;
        tex_coord_ = tex_coords;
        color_ = colors;
        index_ = indices;

        if (!bone_index_.empty()) {
            bone_index_.resize(position_.size(), IVec4(-1, -1, -1, -1));
            bone_weight_.resize(position_.size(), Vec4::Zero());
        }
        calculate_bounds();
    }

    create_gpu_buffers();
    mark_dirty();
}

void Mesh::create_gpu_buffers() {
    if (!EngineContext::rhi()) {
        return;
    }

    const bool batch_uploads = AssetManager::is_upload_batch_active();
    EngineContext::run_device_task([this, batch_uploads] {
        if (!position_.empty()) {
            vertex_buffer_ = std::make_shared<VertexBuffer>(/*static_storage=*/true);
            vertex_buffer_->set_position(position_);
            if (!normal_.empty()) {
                vertex_buffer_->set_normal(normal_);
            }
            if (!tangent_.empty()) {
                vertex_buffer_->set_tangent(tangent_);
            }
            if (!tex_coord_.empty()) {
                vertex_buffer_->set_tex_coord(tex_coord_);
            }
            if (!color_.empty()) {
                vertex_buffer_->set_color(color_);
            }
            if (!bone_index_.empty()) {
                vertex_buffer_->set_bone_index(bone_index_);
            }
            if (!bone_weight_.empty()) {
                vertex_buffer_->set_bone_weight(bone_weight_);
            }
        }

        if (!index_.empty()) {
            index_buffer_ = std::make_shared<IndexBuffer>(/*static_storage=*/true);
            index_buffer_->set_index(index_);
        }
        EngineContext::rhi()->get_immediate_command()->finish_asset_upload(batch_uploads);
    });
}

void Mesh::calculate_bounds() {
    if (position_.empty()) {
        bounding_box_ = BoundingBox{};
        bounding_sphere_ = BoundingSphere{};
        return;
    }

    bounding_box_.min = position_[0];
    bounding_box_.max = position_[0];
    
    for (const auto& pos : position_) {
        bounding_box_.min = bounding_box_.min.cwiseMin(pos);
        bounding_box_.max = bounding_box_.max.cwiseMax(pos);
    }

    Vec3 center = (bounding_box_.min + bounding_box_.max) * 0.5f;
    float radius = (bounding_box_.max - bounding_box_.min).norm() * 0.5f;
    bounding_sphere_ = BoundingSphere{center, radius};
}

void Mesh::merge(const Mesh& other) {
    assert(!other.position_.empty() && "Mesh::merge: cannot merge empty mesh");
    {
        std::scoped_lock lock(cluster_mutex_);
        cluster_geometry_.reset();
        visibility_hash_.reset();
        const auto vertex_offset = static_cast<uint32_t>(position_.size());

        position_.insert(position_.end(), other.position_.begin(), other.position_.end());
        normal_.insert(normal_.end(), other.normal_.begin(), other.normal_.end());
        tangent_.insert(tangent_.end(), other.tangent_.begin(), other.tangent_.end());
        tex_coord_.insert(tex_coord_.end(), other.tex_coord_.begin(), other.tex_coord_.end());
        color_.insert(color_.end(), other.color_.begin(), other.color_.end());
        bone_index_.insert(bone_index_.end(), other.bone_index_.begin(), other.bone_index_.end());
        bone_weight_.insert(bone_weight_.end(), other.bone_weight_.begin(), other.bone_weight_.end());

        for (uint32_t idx : other.index_) {
            index_.push_back(idx + vertex_offset);
        }
        calculate_bounds();
    }

    create_gpu_buffers();
    mark_dirty();
}
