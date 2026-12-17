#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>

namespace goalx {

enum : std::uint8_t { required = 0, optional = 1 };

struct FieldSpec {
    std::uint16_t offset; // Offset of the member in the node.
    std::uint8_t size;    // Size of the member (must be 1, 2, 4 or 8).
    const char* name;     // Name of the schema field.
    std::uint8_t flags;
};

/* Checks the member's type once, then keeps only its offset and size. */
template <class Member>
consteval FieldSpec make_field(std::size_t offset, const char* name, std::uint8_t flags) {
    static_assert(std::is_unsigned_v<Member>, "A node property must be an unsigned integer!");
    static_assert(sizeof(Member) == 1 || sizeof(Member) == 2 || sizeof(Member) == 4 ||
                  sizeof(Member) == 8);
    return FieldSpec{static_cast<std::uint16_t>(offset), sizeof(Member), name, flags};
}

template <class NodeProperties>
struct NodeSpec;

/* Writes v to a node member of Size bytes (1, 2, 4 or 8) at dst, without assuming its alignment. */
template <std::uint8_t Size>
[[gnu::always_inline]] inline void store_member(std::byte* dst, std::uint64_t v) {
    using T = std::conditional_t<
        Size == 1, std::uint8_t,
        std::conditional_t<Size == 2, std::uint16_t,
                           std::conditional_t<Size == 4, std::uint32_t, std::uint64_t>>>;
    const T x = static_cast<T>(v);
    std::memcpy(dst, &x, sizeof x);
}

} // namespace goalx