#pragma once

#include "TraceSchema.hpp"

#include <concepts>
#include <cstddef>
#include <cstdint>

namespace goalx {

/* Indicating `count` appendix entries starting at entry `first`. */
struct EdgeRange {
    std::uint32_t count, first;
};

/*
 * A record decoder. Every call gets the record and where it is (rank, index
 * in the rank), so decoders with per-rank state (the C decoder table, the
 * pre-decoding "free" decoder, plugins) fit as well as stateless ones. How a
 * decoder is created depends on the decoder, so that is not part of this.
 */
template <class D>
concept Decoder = requires(const D& d, const std::byte* rec, std::uint32_t rank, std::uint32_t idx,
                           typename D::node_type& node) {
    typename D::node_type; // What read_node fills.
    { d.read_node(rec, rank, idx, node) } -> std::same_as<void>;
    { d.depcnt(rec, rank, idx) } -> std::same_as<std::uint32_t>;
    { d.done_edges(rec, rank, idx) } -> std::same_as<EdgeRange>;
    { d.start_edges(rec, rank, idx) } -> std::same_as<EdgeRange>;
    { d.name() } -> std::convertible_to<const char*>; // Used for messages and benchmarks.
};

} // namespace goalx
