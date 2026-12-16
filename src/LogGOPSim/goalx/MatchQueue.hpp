// The matching queue of one rank: its posted receives or its unexpected messages.
//
// It replaces the std::list and matches the same way. A search finds the oldest element
// whose src and tag match. ANY_SOURCE and ANY_TAG are allowed on both sides. That element
// is removed and the others keep their order.
//
// Why it is faster than the list:
// - The (src, tag) keys sit in one array, 8 bytes each. A search reads this array from
//   start to end, which the CPU prefetches well. The list followed one pointer per element.
// - The elements sit in a separate pool, so a search never reads them. Next to each key
//   is the 4-byte number of its element's slot in the pool.
// - A removal shifts the shorter side of the arrays by one position (12 bytes per element).
//   Taking the front element shifts nothing. A removal never costs more than its search.
// - When neither the request nor any queued element uses a wildcard, checking a key is one
//   64-bit compare, and the compiler checks several keys at once. Otherwise each key gets
//   the full wildcard test. wild_ counts the queued elements that use a wildcard.
//
// The live elements are at positions head_ to keys_.size() - 1.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace goalx {

template <class T> class MatchQueue {
public:
    using value_type = T;
    static constexpr std::uint32_t kAny = ~std::uint32_t{0}; // ANY_SOURCE == ANY_TAG

    std::size_t size() const { return keys_.size() - head_; }
    bool empty() const { return keys_.size() == head_; }
    class const_iterator { // elements in arrival order
    public:
        const_iterator(const MatchQueue* q, std::size_t i) : q_(q), i_(i) {}
        const T& operator*() const { return q_->slots_[q_->slot_[i_]]; }
        const_iterator& operator++() { ++i_; return *this; }
        bool operator!=(const const_iterator& o) const { return i_ != o.i_; }
    private:
        const MatchQueue* q_;
        std::size_t i_;
    };
    const_iterator begin() const { return const_iterator(this, head_); }
    const_iterator end() const { return const_iterator(this, keys_.size()); }

    void push_back(const T& e) {
        if (head_ != 0 && head_ >= 4096 && head_ >= size()) compact();
        std::uint32_t s;
        if (free_.empty()) {
            s = static_cast<std::uint32_t>(slots_.size());
            slots_.push_back(e);
        } else {
            s = free_.back();
            free_.pop_back();
            slots_[s] = e;
        }
        keys_.push_back(pack(e.src, e.tag));
        slot_.push_back(s);
        wild_ += e.src == kAny || e.tag == kAny;
    }

    // position (0 = front) of the first element matching (src, tag), -1 if none
    long find(std::uint32_t src, std::uint32_t tag) const {
        const std::uint64_t* k = keys_.data();
        const std::size_t n = keys_.size();
        const unsigned src_any = src == kAny, tag_any = tag == kAny;
        std::size_t i = head_;
        if (wild_ == 0 && !src_any && !tag_any) { // exact keys only
            const std::uint64_t want = pack(src, tag);
            for (; i + 8 <= n; i += 8) {
                unsigned any = 0;
                for (unsigned j = 0; j < 8; j++) any |= static_cast<unsigned>(k[i + j] == want);
                if (any) break;
            }
            for (; i < n; i++)
                if (k[i] == want) return static_cast<long>(i - head_);
            return -1;
        }
        for (; i + 8 <= n; i += 8) {
            unsigned mask = 0;
            for (unsigned j = 0; j < 8; j++) mask |= hit(k[i + j], src, tag, src_any, tag_any) << j;
            if (mask) return static_cast<long>(i - head_ + static_cast<std::size_t>(__builtin_ctz(mask)));
        }
        for (; i < n; i++)
            if (hit(k[i], src, tag, src_any, tag_any)) return static_cast<long>(i - head_);
        return -1;
    }

    // removes and returns the element at position i (from find), keeping the order of the rest
    T take(std::size_t i) {
        const std::size_t p = head_ + i;
        const std::uint32_t s = slot_[p];
        T out = slots_[s];
        free_.push_back(s);
        wild_ -= out.src == kAny || out.tag == kAny;
        // std::copy(_backward) of trivially copyable elements is one memmove per array
        if (i < size() - 1 - i) { // fewer elements in front: move them back by one
            std::copy_backward(keys_.begin() + off(head_), keys_.begin() + off(p), keys_.begin() + off(p + 1));
            std::copy_backward(slot_.begin() + off(head_), slot_.begin() + off(p), slot_.begin() + off(p + 1));
            head_++;
        } else { // fewer behind: move them forward by one
            std::copy(keys_.begin() + off(p + 1), keys_.end(), keys_.begin() + off(p));
            std::copy(slot_.begin() + off(p + 1), slot_.end(), slot_.begin() + off(p));
            keys_.pop_back();
            slot_.pop_back();
        }
        if (empty()) { // reuse the arrays from the start
            keys_.clear();
            slot_.clear();
            head_ = 0;
        }
        return out;
    }

private:
    static std::uint64_t pack(std::uint32_t src, std::uint32_t tag) { return std::uint64_t{src} << 32 | tag; }
    static unsigned hit(std::uint64_t k, std::uint32_t src, std::uint32_t tag, unsigned src_any, unsigned tag_any) {
        const std::uint32_t ks = static_cast<std::uint32_t>(k >> 32), kt = static_cast<std::uint32_t>(k);
        const unsigned s = static_cast<unsigned>(ks == src) | static_cast<unsigned>(ks == kAny) | src_any;
        const unsigned t = static_cast<unsigned>(kt == tag) | static_cast<unsigned>(kt == kAny) | tag_any;
        return s & t;
    }
    static std::ptrdiff_t off(std::size_t i) { return static_cast<std::ptrdiff_t>(i); }
    void compact() { // drop the removed front part once it is at least as long as the live part
        keys_.erase(keys_.begin(), keys_.begin() + static_cast<std::ptrdiff_t>(head_));
        slot_.erase(slot_.begin(), slot_.begin() + static_cast<std::ptrdiff_t>(head_));
        head_ = 0;
    }

    std::vector<std::uint64_t> keys_; // src << 32 | tag, in arrival order
    std::vector<std::uint32_t> slot_;  // where each element sits in slots_, in arrival order
    std::vector<T> slots_;             // the elements
    std::vector<std::uint32_t> free_;  // unused slots
    std::size_t head_ = 0;
    std::size_t wild_ = 0; // live elements with ANY_SOURCE or ANY_TAG
};

} // namespace goalx
