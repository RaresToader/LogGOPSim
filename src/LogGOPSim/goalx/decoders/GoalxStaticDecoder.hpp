#pragma once

#include "TraceSchema.hpp"
#include "goalx/GoalxDecoder.hpp"
#include "goalx/GoalxRequirements.hpp"
#include "goalx/decoders/GoalxLayout.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <string>
#include <type_traits>
#include <utility>

namespace goalx {

/* A string literal as a template argument (the decoder's name). */
template <std::size_t N>
struct FixedString {
    char chars[N];
    constexpr FixedString(const char (&s)[N]) { std::copy_n(s, N, chars); }
};

/*
 * The decoder for one record layout, fixed at compile time: every offset, shift, mask, presence
 * and ANY flag is a constant, so each field read is a load, at most one shift and one mask, and
 * a byte-aligned 8/16/32/64-bit field is a plain load of that size (what the hand-written legacy
 * decoder does). create() accepts only schemas whose layout_of() is exactly L; the simulator falls
 * back to GenericDecoder for every other trace.
 *
 * How the pieces fit together:
 *
 * - The simulator lists the node properties it needs in NodeSpec<Node>. layout_of<Node>(schema)
 *   (GoalxLayout.hpp) turns a trace's schema into a DecoderLayout: where every field's bits are,
 *   with all the validity checks. GenericDecoder keeps the layout as run-time data (one Accessor
 *   per field); StaticDecoder takes it as the template argument L.
 * - txt2bin picks field widths from each trace's data, so layouts differ between traces. A
 *   StaticDecoder therefore exists only for layouts prepared before the build:
 *   `LogGOPSim -f trace --print-layout` prints one as C++, goalx/gen_layouts.sh collects several
 *   into a header with a std::tuple of StaticDecoders. The default header is
 *   decoders/GoalxLayouts.generated.hpp (the legacy layout); `make LogGOPSim-static
 *   LAYOUTS=<header>` builds with another.
 * - Build time: with_decoder() in GoalxLogGOPSim.cpp expands over that tuple. Each entry
 *   instantiates run<D>, Parser<D> and SerializedGraph<D>: a copy of the whole simulation with
 *   the layout's numbers inlined (about 40 KB per layout).
 * - Run time: with_decoder() computes layout_of(schema) once and compares it with each entry's
 *   layout (exact equality, not the schema hash). The first match runs. With no match,
 *   --decoder auto uses GenericDecoder and --decoder static stops with an error. D::name
 *   (e.g. static:legacy) is printed in every TIMING and DECODE line.
 * - tests/goalx/compare_decoders.sh checks that every StaticDecoder gives the same results as
 *   GenericDecoder and as LogGOPSim-classic's fixed decoder.
 */
template <class Node, LayoutOf<Node> L, FixedString Name>
class StaticDecoder {
    static_assert(std::is_standard_layout_v<Node> && std::is_trivially_copyable_v<Node>,
                  "The decoder writes node properties by offset");
    static constexpr auto& field_specs = NodeSpec<Node>::fields;

  public:
    using node_type = Node;
    static constexpr const char* name = Name.chars;
    static constexpr LayoutOf<Node> layout = L;
    static constexpr std::uint8_t edge_bytes = L.edge_bytes; // SerializedGraph reads edges with it

    static std::expected<StaticDecoder, std::string> create(const Schema& schema) {
        auto l = layout_of<Node>(schema);
        if (!l) return std::unexpected(l.error());
        if (*l != L) return std::unexpected(std::string("the trace's layout is not ") + name);
        return StaticDecoder{};
    }

    GOALX_INLINE void read_node(const std::byte* rec, Node& node) const {
        auto* out = reinterpret_cast<std::byte*>(&node);
        [&]<std::size_t... I>(std::index_sequence<I...>) {
            (store_member<field_specs[I].size>(out + field_specs[I].offset, get<L.props[I]>(rec)), ...);
        }(std::make_index_sequence<field_specs.size()>{});
    }

    GOALX_INLINE std::uint32_t depcnt(const std::byte* rec) const {
        return static_cast<std::uint32_t>(get<L.depcnt>(rec));
    }

    GOALX_INLINE EdgeRange done_edges(const std::byte* rec) const {
        return {static_cast<std::uint32_t>(get<L.ndep>(rec)),
                static_cast<std::uint32_t>(get<L.depix>(rec))};
    }

    GOALX_INLINE EdgeRange start_edges(const std::byte* rec) const {
        std::uint32_t first;
        if constexpr (L.sdepix.present())
            first = static_cast<std::uint32_t>(get<L.sdepix>(rec));
        else
            first = static_cast<std::uint32_t>(get<L.depix>(rec) + get<L.ndep>(rec));
        return {static_cast<std::uint32_t>(get<L.nsdep>(rec)), first};
    }

  private:
    template <class T>
    static GOALX_INLINE T load(const std::byte* p) {
        T v;
        std::memcpy(&v, p, sizeof v);
        return v;
    }

    /* The field's value; F.any: all ones of its width is ANY (0xFFFFFFFF). */
    template <FieldLayout F>
    static GOALX_INLINE std::uint64_t get(const std::byte* rec) {
        if constexpr (!F.present()) {
            return F.dflt;
        } else if constexpr (F.shift % 8 == 0 &&
                             (F.width == 8 || F.width == 16 || F.width == 32 || F.width == 64)) {
            // a byte-aligned field of a load's size: a plain load of that size, no shift or mask
            constexpr std::uint32_t at = F.byte_off + F.shift / 8;
            std::uint64_t v;
            if constexpr (F.width == 8) v = load<std::uint8_t>(rec + at);
            else if constexpr (F.width == 16) v = load<std::uint16_t>(rec + at);
            else if constexpr (F.width == 32) v = load<std::uint32_t>(rec + at);
            else v = load<std::uint64_t>(rec + at);
            // at 32 bits, all ones already is 0xFFFFFFFF
            if constexpr (F.any && F.width != 32) {
                if (v == F.mask()) return 0xFFFFFFFFULL;
            }
            return v;
        } else {
            return extract_field(rec, F.byte_off, F.shift, F.mask(), F.any);
        }
    }
};

} // namespace goalx
