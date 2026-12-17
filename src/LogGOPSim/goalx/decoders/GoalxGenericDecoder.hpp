#pragma once

#include "TraceSchema.hpp"
#include "goalx/GoalxDecoder.hpp"
#include "goalx/GoalxRequirements.hpp"
#include "goalx/decoders/GoalxLayout.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <string>
#include <type_traits>
#include <utility>

namespace goalx {

/*
 * The generic decoder: everything about the layout is decided at run time. create() computes the
 * layout for NodeProperties (layout_of: NodeSpec<NodeProperties> matched against the schema by
 * field name, the graph fields by kind) and keeps one Accessor per field. The members' offsets
 * and sizes come from NodeSpec at compile time.
 */
template <typename NodeProperties>
class GenericDecoder {
    static_assert(std::is_standard_layout_v<NodeProperties> &&
                      std::is_trivially_copyable_v<NodeProperties>,
                  "The decoder writes node properties by offset");

    static constexpr auto& field_specs = NodeSpec<NodeProperties>::fields;

  public:
    using node_type = NodeProperties;
    static constexpr const char* name = "GenericDecoder";

    /* The decoder or the error when the schema doesn't provide what NodeProperties + graph need. */
    static std::expected<GenericDecoder, std::string> create(const Schema& schema);

    /* The decoder for a layout computed by layout_of<NodeProperties>. */
    explicit GenericDecoder(const LayoutOf<NodeProperties>& layout);

    /* Writes every property of NodeProperties: an absent optional field writes its default (0). */
    void read_node(const std::byte* rec, NodeProperties& node) const;

    /* The node's initial number of dependencies. */
    std::uint32_t depcnt(const std::byte* rec) const;

    /* The nodes waiting for this one to finish. */
    EdgeRange done_edges(const std::byte* rec) const;

    /* The nodes waiting for this one to start. */
    EdgeRange start_edges(const std::byte* rec) const;

  private:
    /* A present field's value (extract_field); Any: check for ANY if the field can hold it. */
    template <bool Any>
    static GOALX_INLINE std::uint64_t read(const Accessor& a, const std::byte* rec) {
        return extract_field(rec, a.byte_off, a.shift, a.mask, Any && a.any_sentinel);
    }

    /* The value of node property I (field_specs[I]) in the record. */
    template <std::size_t I>
    std::uint64_t value(const std::byte* rec) const;

    std::array<Accessor, field_specs.size()> props_; // Absent: present = false, value dflt.
    Accessor depcnt_, ndep_, depix_, nsdep_, sdepix_;
};

template <class NodeProperties>
std::expected<GenericDecoder<NodeProperties>, std::string>
GenericDecoder<NodeProperties>::create(const Schema& schema) {
    return layout_of<NodeProperties>(schema).transform(
        [](const LayoutOf<NodeProperties>& l) { return GenericDecoder(l); });
}

template <class NodeProperties>
GenericDecoder<NodeProperties>::GenericDecoder(const LayoutOf<NodeProperties>& l)
    : depcnt_{l.depcnt.accessor()}, ndep_{l.ndep.accessor()}, depix_{l.depix.accessor()},
      nsdep_{l.nsdep.accessor()}, sdepix_{l.sdepix.accessor()} {
    for (std::size_t i = 0; i < props_.size(); i++) props_[i] = l.props[i].accessor();
}

template <typename NodeProperties>
GOALX_INLINE void GenericDecoder<NodeProperties>::read_node(const std::byte* rec, NodeProperties& node) const {
    auto* out = reinterpret_cast<std::byte*>(&node);
    // Unrolled at compile time: each member's offset and size are constants, so every store is a
    // plain move. layout_of() guarantees required fields are present: they skip the presence check.
    [&]<std::size_t... I>(std::index_sequence<I...>) {
        (store_member<field_specs[I].size>(out + field_specs[I].offset, value<I>(rec)), ...);
    }(std::make_index_sequence<field_specs.size()>{});
}

template <typename NodeProperties>
template <std::size_t I>
GOALX_INLINE std::uint64_t GenericDecoder<NodeProperties>::value(const std::byte* rec) const {
    if constexpr (field_specs[I].flags & optional) {
        if (!props_[I].present) return props_[I].dflt;
    }
    return read<true>(props_[I], rec);
}

template <typename NodeProperties>
GOALX_INLINE std::uint32_t GenericDecoder<NodeProperties>::depcnt(const std::byte* rec) const {
    return static_cast<std::uint32_t>(read<false>(depcnt_, rec));
}

template <typename NodeProperties>
GOALX_INLINE EdgeRange GenericDecoder<NodeProperties>::done_edges(const std::byte* rec) const {
    return {static_cast<std::uint32_t>(read<false>(ndep_, rec)),
            static_cast<std::uint32_t>(read<false>(depix_, rec))};
}

template <typename NodeProperties>
GOALX_INLINE EdgeRange GenericDecoder<NodeProperties>::start_edges(const std::byte* rec) const {
    std::uint32_t first =
        sdepix_.present
            ? static_cast<std::uint32_t>(read<false>(sdepix_, rec))
            : static_cast<std::uint32_t>(read<false>(depix_, rec) + read<false>(ndep_, rec));
    return {static_cast<std::uint32_t>(read<false>(nsdep_, rec)), first};
}

} // namespace goalx