#include "engine/function/render/graph/rdg_node.h"

void RDGTextureNode::for_each_pass(const std::function<void(RDGTextureEdgeRef, RDGPassNodeRef)>& func) {
    for (auto& edge : InEdges<RDGTextureEdge>()) func(edge, edge->From<RDGPassNode>());
    for (auto& edge : OutEdges<RDGTextureEdge>()) func(edge, edge->To<RDGPassNode>());
}

void RDGBufferNode::for_each_pass(const std::function<void(RDGBufferEdgeRef, RDGPassNode*)>& func) {
    for (auto& edge : InEdges<RDGBufferEdge>()) func(edge, edge->From<RDGPassNode>());
    for (auto& edge : OutEdges<RDGBufferEdge>()) func(edge, edge->To<RDGPassNode>());
}

void RDGPassNode::refresh_resource_edges() {
    const std::array counts{in_edges_.size(), out_edges_.size()};
    if (cached_edge_counts_ == counts) return;
    cached_edge_counts_ = counts;
    texture_edges_.clear();
    buffer_edges_.clear();

    auto append = [&](DependencyGraph::Edge* raw, bool outgoing) {
        auto* edge = dynamic_cast<RDGEdge*>(raw);
        if (!edge) return;
        if (edge->edge_type() == RDG_EDGE_TYPE_TEXTURE) {
            if (auto* texture = dynamic_cast<RDGTextureEdge*>(edge)) {
                auto* node = outgoing ? texture->To<RDGTextureNode>() : texture->From<RDGTextureNode>();
                texture_edges_.emplace_back(texture, node);
            }
        } else if (edge->edge_type() == RDG_EDGE_TYPE_BUFFER) {
            if (auto* buffer = dynamic_cast<RDGBufferEdge*>(edge)) {
                auto* node = outgoing ? buffer->To<RDGBufferNode>() : buffer->From<RDGBufferNode>();
                buffer_edges_.emplace_back(buffer, node);
            }
        }
    };
    for (auto* edge : in_edges_) append(edge, false);
    for (auto* edge : out_edges_) append(edge, true);
}

void RDGPassNode::for_each_texture(const std::function<void(RDGTextureEdgeRef, RDGTextureNodeRef)>& func) {
    refresh_resource_edges();
    for (const auto& [edge, node] : texture_edges_) func(edge, node);
}

void RDGPassNode::for_each_buffer(const std::function<void(RDGBufferEdgeRef, RDGBufferNodeRef)>& func) {
    refresh_resource_edges();
    for (const auto& [edge, node] : buffer_edges_) func(edge, node);
}
