#pragma once

#include "engine/core/reflect/math_reflect.h"
#include "engine/function/render/data/render_structs.h"
#include "engine/function/render/render_resource/buffer.h"
#include "engine/function/render/render_resource/mesh_clusters.h"
#include "engine/function/asset/asset.h"
#include "engine/function/asset/asset_macros.h"
#include <cereal/access.hpp>
#include <cereal/types/memory.hpp>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

/**
 * @brief CPU-side mesh data structure containing vertex attributes and bone information
 * 
 * This is a standalone asset that can be shared between Models.
 * For example, LOD meshes or instanced rendering can reuse the same Mesh asset.
 */
class Mesh : public Asset {
public:
    Mesh() = default;
    explicit Mesh(const std::string& name);
    ~Mesh();

    virtual std::string_view get_asset_type_name() const override { return "Mesh Asset"; }
    virtual AssetType get_asset_type() const override { return AssetType::Mesh; }
    virtual void on_load() override;
    virtual void on_save() override;

    /**
     * @brief Load a mesh from a mesh asset file
     * @param path Virtual path to the mesh asset
     * @return Shared pointer to the loaded mesh
     */
    static std::shared_ptr<Mesh> Load(const std::string& path);

    /**
     * @brief Create mesh from raw vertex data
     * @param positions Vertex positions
     * @param normals Vertex normals
     * @param tangents Vertex tangents
     * @param tex_coords Texture coordinates
     * @param indices Index data
     * @return Shared pointer to the created mesh
     */
    static std::shared_ptr<Mesh> Create(
        const std::vector<Vec3>& positions,
        const std::vector<Vec3>& normals,
        const std::vector<Vec4>& tangents,
        const std::vector<Vec2>& tex_coords,
        const std::vector<uint32_t>& indices,
        const std::string& name = ""
    );

    // Data access
    inline const std::vector<Vec3>& get_positions() const { return position_; }
    inline const std::vector<Vec3>& get_normals() const { return normal_; }
    inline const std::vector<Vec4>& get_tangents() const { return tangent_; }
    inline const std::vector<Vec2>& get_tex_coords() const { return tex_coord_; }
    inline const std::vector<Vec3>& get_colors() const { return color_; }
    // Front faces use counter-clockwise winding in the rasterizer.
    inline const std::vector<uint32_t>& get_indices() const { return index_; }
    uint64_t visibility_geometry_hash();
    inline const std::vector<IVec4>& get_bone_indices() const { return bone_index_; }
    inline const std::vector<Vec4>& get_bone_weights() const { return bone_weight_; }

    // Buffer access
    inline VertexBufferRef get_vertex_buffer() const { return vertex_buffer_; }
    inline IndexBufferRef get_index_buffer() const { return index_buffer_; }

    // Bounding volumes
    inline const BoundingBox& get_bounding_box() const { return bounding_box_; }
    inline const BoundingSphere& get_bounding_sphere() const { return bounding_sphere_; }
    std::shared_ptr<const render::MeshClusterGeometry> prepare_cluster_geometry();
    void bake_cluster_geometry();

    // Statistics
    inline uint32_t get_vertex_count() const { return static_cast<uint32_t>(position_.size()); }
    inline uint32_t get_index_count() const { return static_cast<uint32_t>(index_.size()); }
    inline const std::string& get_mesh_name() const { return name_; }

    /**
     * @brief Set mesh data and create GPU buffers
     * @param positions Vertex positions (required)
     * @param normals Vertex normals (optional)
     * @param tangents Vertex tangents (optional)
     * @param tex_coords Texture coordinates (optional)
     * @param colors Vertex colors (optional)
     * @param indices Index data (required)
     */
    void set_data(
        const std::vector<Vec3>& positions,
        const std::vector<uint32_t>& indices,
        const std::vector<Vec3>& normals = {},
        const std::vector<Vec4>& tangents = {},
        const std::vector<Vec2>& tex_coords = {},
        const std::vector<Vec3>& colors = {}
    );

    /**
     * @brief Merge another mesh into this one
     * @param other The mesh to merge from
     */
    void merge(const Mesh& other);

    // Bone information for skeletal animation
    struct BoneInfo {
        int index;
        std::string name;
        Mat4 offset;
        
        template<class Archive>
        void serialize(Archive& ar) {
            ar(cereal::make_nvp("index", index));
            ar(cereal::make_nvp("name", name));
            ar(cereal::make_nvp("offset", offset));
        }
    };
    
    inline const std::vector<BoneInfo>& get_bones() const { return bones_; }
    void set_bones(const std::vector<BoneInfo>& bones) { bones_ = bones; }

    template<class Archive>
    void serialize(Archive& ar) {
        std::scoped_lock lock(cluster_mutex_);
        if constexpr (Archive::is_loading::value) {
            cluster_geometry_.reset();
            visibility_hash_.reset();
        }
        ar(cereal::base_class<Asset>(this));
        ar(cereal::make_nvp("name", name_));
        const auto cluster_archive = serialize_vertices(ar);
        // Mesh archives use the original index order. Convert at the archive
        // boundary so existing assets and counter-clockwise draws both work.
        if constexpr (Archive::is_loading::value) {
            ar(cereal::make_nvp("index", index_));
            reverse_triangle_winding(index_);
        } else {
            auto stored_indices = index_;
            reverse_triangle_winding(stored_indices);
            ar(cereal::make_nvp("index", stored_indices));
        }
        ar(cereal::make_nvp("bones", bones_));
        ar(cereal::make_nvp("bounding_box", bounding_box_));
        ar(cereal::make_nvp("bounding_sphere", bounding_sphere_));
        if constexpr (std::is_same_v<Archive, cereal::BinaryInputArchive> ||
            std::is_same_v<Archive, cereal::BinaryOutputArchive>) {
            if (cluster_archive != ClusterArchive::None) {
                if constexpr (Archive::is_loading::value) {
                    cluster_geometry_ = std::make_shared<render::MeshClusterGeometry>();
                    cluster_geometry_->positions = position_;
                }
                serialize_cluster_table(ar, *cluster_geometry_);
                if (cluster_archive == ClusterArchive::Lod) {
                    if constexpr (Archive::is_loading::value) cluster_geometry_->cluster_lod.emplace();
                    auto& lod = *cluster_geometry_->cluster_lod;
                    serialize_cluster_table(ar, lod);
                    serialize_vertex_array(ar, lod.selection);
                    if constexpr (Archive::is_loading::value) {
                        if (lod.clusters.empty() || lod.selection.size() != lod.clusters.size())
                            cluster_geometry_->cluster_lod.reset();
                    }
                }
            }
        }
    }

private:
    enum class ClusterArchive { None, Flat, Lod };

    template<class Archive, class T>
    static void serialize_vertex_array(Archive& ar, std::vector<T>& values) {
        static_assert(std::is_trivially_copyable_v<T>);
        auto count = static_cast<cereal::size_type>(values.size());
        ar(count);
        if constexpr (Archive::is_loading::value) values.resize(static_cast<size_t>(count));
        if (!values.empty()) ar(cereal::binary_data(values.data(), values.size() * sizeof(T)));
    }

    template<class Archive>
    static void serialize_cluster_table(Archive& ar, render::MeshClusterTable& table) {
        serialize_vertex_array(ar, table.clusters);
        serialize_vertex_array(ar, table.vertex_indices);
        serialize_vertex_array(ar, table.packed_triangles);
    }

    template<class Archive>
    ClusterArchive serialize_vertices(Archive& ar) {
        if constexpr (std::is_same_v<Archive, cereal::BinaryInputArchive> ||
            std::is_same_v<Archive, cereal::BinaryOutputArchive>) {
            constexpr cereal::size_type raw_vertex_arrays = UINT64_MAX;
            constexpr cereal::size_type raw_vertices_with_clusters = UINT64_MAX - 1;
            constexpr cereal::size_type raw_vertices_with_cluster_lod = UINT64_MAX - 2;
            auto marker = cluster_geometry_ ? raw_vertices_with_clusters : raw_vertex_arrays;
            if (cluster_geometry_ && cluster_geometry_->cluster_lod) marker = raw_vertices_with_cluster_lod;
            ar(marker);
            if constexpr (Archive::is_loading::value) {
                if (marker != raw_vertex_arrays && marker != raw_vertices_with_clusters && marker != raw_vertices_with_cluster_lod) {
                    // Legacy binary meshes put the position count here, followed by compact text vectors.
                    Utils::load_compact_vector_elements(ar, position_, 3, marker);
                    ar(normal_, tangent_, tex_coord_, color_, bone_index_, bone_weight_);
                    return ClusterArchive::None;
                }
            }
            static_assert(sizeof(Vec2) == 2 * sizeof(float) && sizeof(Vec3) == 3 * sizeof(float) &&
                sizeof(Vec4) == 4 * sizeof(float) && sizeof(IVec4) == 4 * sizeof(int));
            serialize_vertex_array(ar, position_);
            serialize_vertex_array(ar, normal_);
            serialize_vertex_array(ar, tangent_);
            serialize_vertex_array(ar, tex_coord_);
            serialize_vertex_array(ar, color_);
            serialize_vertex_array(ar, bone_index_);
            serialize_vertex_array(ar, bone_weight_);
            if (marker == raw_vertices_with_cluster_lod) return ClusterArchive::Lod;
            return marker == raw_vertices_with_clusters ? ClusterArchive::Flat : ClusterArchive::None;
        } else {
            ar(cereal::make_nvp("position", position_));
            ar(cereal::make_nvp("normal", normal_));
            ar(cereal::make_nvp("tangent", tangent_));
            ar(cereal::make_nvp("tex_coord", tex_coord_));
            ar(cereal::make_nvp("color", color_));
            ar(cereal::make_nvp("bone_index", bone_index_));
            ar(cereal::make_nvp("bone_weight", bone_weight_));
            return ClusterArchive::None;
        }
    }

    // CPU data
    std::string name_;
    std::vector<Vec3> position_;
    std::vector<Vec3> normal_;
    std::vector<Vec4> tangent_;
    std::vector<Vec2> tex_coord_;
    std::vector<Vec3> color_;
    std::vector<IVec4> bone_index_;
    std::vector<Vec4> bone_weight_;
    std::vector<uint32_t> index_;
    std::vector<BoneInfo> bones_;
    std::mutex cluster_mutex_;
    std::optional<uint64_t> visibility_hash_;
    std::shared_ptr<render::MeshClusterGeometry> cluster_geometry_;

    // Bounding volumes
    BoundingBox bounding_box_;
    BoundingSphere bounding_sphere_;

    // GPU resources (transient, not serialized)
    VertexBufferRef vertex_buffer_;
    IndexBufferRef index_buffer_;

    void create_gpu_buffers();
    void calculate_bounds();
    static void reverse_triangle_winding(std::vector<uint32_t>& indices);

    friend class cereal::access;
};

using MeshRef = std::shared_ptr<Mesh>;
