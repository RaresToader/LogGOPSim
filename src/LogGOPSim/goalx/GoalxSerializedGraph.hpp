#pragma once

#include "goalx/GoalxDecoder.hpp"
#include "goalx/GoalxFileManager.hpp"
#include "goalx/GoalxFormat.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ostream>
#include <type_traits>
#include <vector>

namespace goalx {

/*
 * One rank's dependency graph, read in place from the mapping. Only the
 * offsets of the executable nodes are kept; a node is decoded once, straight
 * into the caller's struct, when it is handed out. Offsets and dependents
 * lists are checked against the rank's block, so a corrupt trace ends the
 * program with a message instead of reading outside the mapping.
 */
/* A node and where it is; what the graph hands out is derived from this. */
template <class NodeProperties>
struct IdentifiableNode : NodeProperties {
    std::uint32_t offset;
    std::uint32_t rank;
};

template <Decoder D>
class SerializedGraph {
  public:
    using NodeProperties = typename D::node_type;
    using IdentifiableNode = goalx::IdentifiableNode<NodeProperties>;

    SerializedGraph(const RankBlock& block, std::uint32_t rank, const Schema& schema,
                    const D& decoder);

    /* Appends the executable nodes to out (decoding each) and forgets them. */
    template <typename OutputNode>
        requires(std::is_trivially_copyable_v<OutputNode> &&
                 std::is_base_of_v<IdentifiableNode, OutputNode>)
    void GetExecutableNodes(std::vector<OutputNode>& out);

    void MarkNodeAsStarted(std::uint32_t offset) {
        check_offset(offset);
        release(decoder_->start_edges(record(offset), my_rank_, offset));
    }

    void MarkNodeAsDone(std::uint32_t offset) {
        check_offset(offset);
        release(decoder_->done_edges(record(offset), my_rank_, offset));
    }

    std::uint32_t num_nodes() const { return num_nodes_; }

    /* Produces a dot representation of the graph. This is useful for debugging purposes. */
    void write_as_dot(std::ostream& out) const;

  private:
    const std::byte* roots_;
    const std::byte* records_;
    const std::byte* appendix_;
    std::uint64_t num_entries_;
    std::uint32_t num_root_nodes_;
    std::uint32_t num_nodes_;
    std::uint32_t my_rank_;
    std::uint32_t entry_mask_;
    std::uint16_t record_bytes_;
    std::uint8_t edge_bytes_;
    const D* decoder_; // outlives the graph
    std::vector<std::uint32_t> executable_; // offsets

    /* 0 = untouched; otherwise = outstanding dependencies + 1. */
    std::vector<std::uint32_t> remaining_dependencies_;

    const std::byte* record(std::uint32_t offset) const {
        return records_ + std::size_t{record_bytes_} * offset;
    }

    /* Entry i of a list: one 4-byte load, masked. A rank's lists are followed by its
     * records, the next rank or the padding, so the load stays inside the mapping. */
    std::uint32_t entry(const std::byte* base, std::uint64_t i) const {
        std::uint32_t v;
        std::memcpy(&v, base + i * edge_bytes_, sizeof v);
        return v & entry_mask_;
    }

    void check_offset(std::uint32_t offset) const {
        if (offset >= num_nodes_) {
            goalx::println(stderr, "[rank {}] got offset {}, have {} nodes", my_rank_, offset,
                    num_nodes_);
            std::exit(EXIT_FAILURE);
        }
    }

    void check_list(EdgeRange e) const {
        if (std::uint64_t{e.first} + e.count > num_entries_) {
            goalx::println(stderr, "[rank {}] dependents list {}+{} runs past the appendix ({} entries)",
                    my_rank_, e.first, e.count, num_entries_);
            std::exit(EXIT_FAILURE);
        }
    }

    /* Decrements each dependent's counter; those with none left become executable. */
    void release(EdgeRange edges);
};

template <Decoder D>
SerializedGraph<D>::SerializedGraph(const RankBlock& block, std::uint32_t rank,
                                    const Schema& schema, const D& decoder)
    : roots_{block.roots}, records_{block.records}, appendix_{block.appendix},
      num_entries_{block.num_entries}, num_root_nodes_{block.num_roots},
      num_nodes_{block.num_nodes}, my_rank_{rank},
      entry_mask_{schema.edge_bytes >= 4 ? 0xFFFFFFFFu : (1u << (8 * schema.edge_bytes)) - 1},
      record_bytes_{schema.record_bytes}, edge_bytes_{schema.edge_bytes}, decoder_{&decoder},
      remaining_dependencies_(num_nodes_, 0) {
    executable_.reserve(num_root_nodes_);
    for (std::uint32_t i = 0; i < num_root_nodes_; i++) {
        const std::uint32_t offset = entry(roots_, i);
        check_offset(offset);
        executable_.push_back(offset);
    }
}

template <Decoder D>
template <typename OutputNode>
    requires(std::is_trivially_copyable_v<OutputNode> &&
             std::is_base_of_v<typename SerializedGraph<D>::IdentifiableNode, OutputNode>)
void SerializedGraph<D>::GetExecutableNodes(std::vector<OutputNode>& out) {
    for (const std::uint32_t offset : executable_) {
        OutputNode& node = out.emplace_back();
        decoder_->read_node(record(offset), my_rank_, offset, static_cast<NodeProperties&>(node));
        node.offset = offset;
        node.rank = my_rank_;
    }
    executable_.clear();
}

template <Decoder D>
void SerializedGraph<D>::release(EdgeRange edges) {
    if (edges.count == 0) return; // old legacy files hold sentinels in the index of empty lists
    check_list(edges);
    for (std::uint32_t i = 0; i < edges.count; ++i) {
        const std::uint32_t dependent = entry(appendix_, std::uint64_t{edges.first} + i);
        check_offset(dependent);
        std::uint32_t r = remaining_dependencies_[dependent];
        if (r == 0) r = decoder_->depcnt(record(dependent), my_rank_, dependent) + 1;
        remaining_dependencies_[dependent] = --r;
        if (r == 1) executable_.push_back(dependent);
    }
}

template <Decoder D>
void SerializedGraph<D>::write_as_dot(std::ostream& out) const {
    out << "digraph rank" << my_rank_ << " {\n";
    for (std::uint32_t offset = 0; offset < num_nodes_; ++offset) {
        out << goalx::format("  n{} [label=\"{}\"];\n", offset, offset);
        const auto edges = [&](EdgeRange e, const char* attrs) {
            if (e.count == 0) return;
            check_list(e);
            for (std::uint32_t i = 0; i < e.count; ++i) {
                out << goalx::format("  n{} -> n{}{};\n", offset,
                              entry(appendix_, std::uint64_t{e.first} + i), attrs);
            }
        };
        edges(decoder_->done_edges(record(offset), my_rank_, offset), "");
        edges(decoder_->start_edges(record(offset), my_rank_, offset),
              " [style=dashed, label=\"start\"]");
    }
    out << "}\n";
}

} // namespace goalx
