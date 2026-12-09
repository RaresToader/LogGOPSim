#pragma once

#include "GoalxDecoders.hpp"
#include "goalx/GoalxDecoder.hpp"
#include "goalx/GoalxFileManager.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace goalx {

/* A node struct a goalx_op_t can be copied into. */
template <class N>
concept OpNode = requires(N n) {
    n.type;
    n.peer;
    n.size;
    n.tag;
    n.cpu;
    n.nic;
};

/*
 * A decoder behind the C decoder table (goalx_decoder.h): the built-in
 * interp, interp-generic, fixed and free decoders, registered ones and
 * plugin:<path.so>, optionally wrapped to record every call (--record-calls).
 * Every call goes through the table's function pointers, as in the classic
 * simulator, so all of these are measured with the same dispatch cost.
 */
template <OpNode NodeProperties>
class TableDecoder {
  public:
    using node_type = NodeProperties;

    /*
     * name: auto (fixed for legacy traces, interp for GOALX) or any name
     * goalx_create_decoder knows; custom: custom fields the simulator reads
     * with get_custom (slot = position); record: --record-calls file or null.
     * Null and err set if the decoder cannot be created.
     */
    static std::unique_ptr<TableDecoder> create(const GoalxFileManager& fm, std::string name,
                                                const std::vector<std::string>& custom,
                                                const char* record, std::string* err);

    ~TableDecoder() {
        if (d_ != nullptr) d_->destroy(d_);
    }
    TableDecoder(const TableDecoder&) = delete;
    TableDecoder& operator=(const TableDecoder&) = delete;

    void read_node(const std::byte* rec, std::uint32_t rank, std::uint32_t idx,
                   NodeProperties& node) const {
        goalx_op_t op;
        d_->decode_op(d_, rs_[rank], u8(rec), idx, &op);
        node.type = op.type;
        node.peer = op.peer;
        node.size = op.size;
        node.tag = op.tag;
        node.cpu = cpu_slot_ < 0 ? op.cpu : custom(rec, rank, idx, cpu_slot_);
        node.nic = nic_slot_ < 0 ? op.nic : custom(rec, rank, idx, nic_slot_);
    }

    std::uint32_t depcnt(const std::byte* rec, std::uint32_t rank, std::uint32_t idx) const {
        return d_->depcnt(d_, rs_[rank], u8(rec), idx);
    }

    EdgeRange done_edges(const std::byte* rec, std::uint32_t rank, std::uint32_t idx) const {
        EdgeRange e;
        d_->done_edges(d_, rs_[rank], u8(rec), idx, &e.count, &e.first);
        return e;
    }

    EdgeRange start_edges(const std::byte* rec, std::uint32_t rank, std::uint32_t idx) const {
        EdgeRange e;
        d_->start_edges(d_, rs_[rank], u8(rec), idx, &e.count, &e.first);
        return e;
    }

    const char* name() const { return d_->name; }

    /* Take every op's CPU (nic == false) or NIC from custom slot `slot`. */
    void set_resource_slot(bool nic, int slot) { (nic ? nic_slot_ : cpu_slot_) = slot; }

    const goalx_decoder_t* table() const { return d_; }
    void* rank_state(std::uint32_t rank) const { return rs_[rank]; }

  private:
    TableDecoder() = default;

    static const std::uint8_t* u8(const std::byte* p) {
        return reinterpret_cast<const std::uint8_t*>(p);
    }
    std::uint8_t custom(const std::byte* rec, std::uint32_t rank, std::uint32_t idx,
                        int slot) const {
        return static_cast<std::uint8_t>(
            d_->get_custom(d_, rs_[rank], u8(rec), idx, static_cast<std::uint16_t>(slot)));
    }

    GoalxSchemaHolder holder_;
    std::vector<goalx_rank_view_t> views_;
    goalx_trace_view_t trace_view_{};
    goalx_decoder_t* d_ = nullptr;
    std::vector<void*> rs_;
    int cpu_slot_ = -1, nic_slot_ = -1;
};

template <OpNode NodeProperties>
std::unique_ptr<TableDecoder<NodeProperties>>
TableDecoder<NodeProperties>::create(const GoalxFileManager& fm, std::string name,
                                     const std::vector<std::string>& custom, const char* record,
                                     std::string* err) {
    std::unique_ptr<TableDecoder> t{new TableDecoder};
    if (!t->holder_.set(fm.schema(), custom, err)) return nullptr;
    t->views_.resize(fm.num_ranks());
    for (std::uint32_t r = 0; r < fm.num_ranks(); r++) {
        const RankBlock& b = fm.ranks()[r];
        t->views_[r].rank = r;
        t->views_[r].num_nodes = b.num_nodes;
        t->views_[r].records = u8(b.records);
        t->views_[r].appendix = u8(b.appendix);
    }
    t->trace_view_.num_ranks = fm.num_ranks();
    t->trace_view_.ranks = t->views_.empty() ? nullptr : t->views_.data();

    if (name == "auto") name = fm.legacy() ? "fixed" : "interp";
    t->d_ = goalx_create_decoder(name.c_str(), &t->holder_.schema, &t->trace_view_, err);
    if (t->d_ == nullptr) return nullptr;
    if (record != nullptr) {
        for (const goalx_rank_view_t& v : t->views_) {
            if (v.num_nodes >= (1u << 30)) {
                *err = "--record-calls needs fewer than 2^30 nodes per rank";
                return nullptr;
            }
        }
        t->d_ = goalx_wrap_recording(t->d_, record);
    }
    t->rs_.resize(fm.num_ranks());
    for (std::uint32_t r = 0; r < fm.num_ranks(); r++) {
        t->rs_[r] = t->d_->bind_rank ? t->d_->bind_rank(t->d_, &t->views_[r]) : nullptr;
    }
    return t;
}

/*
 * The built-in interp or fixed functions called directly instead of through
 * the table, so the compiler can inline them (--bench-inline).
 */
template <OpNode NodeProperties, bool FIXED>
class InlineTableDecoder {
  public:
    using node_type = NodeProperties;

    explicit InlineTableDecoder(const TableDecoder<NodeProperties>& t) : t_{t}, d_{t.table()} {}

    void read_node(const std::byte* rec, std::uint32_t rank, std::uint32_t idx,
                   NodeProperties& node) const {
        goalx_op_t op;
        if constexpr (FIXED) goalx_fixed_decode_op(d_, t_.rank_state(rank), u8(rec), idx, &op);
        else goalx_interp_decode_op(d_, t_.rank_state(rank), u8(rec), idx, &op);
        node.type = op.type;
        node.peer = op.peer;
        node.size = op.size;
        node.tag = op.tag;
        node.cpu = op.cpu;
        node.nic = op.nic;
    }

    std::uint32_t depcnt(const std::byte* rec, std::uint32_t rank, std::uint32_t idx) const {
        if constexpr (FIXED) return goalx_fixed_depcnt(d_, t_.rank_state(rank), u8(rec), idx);
        else return goalx_interp_depcnt(d_, t_.rank_state(rank), u8(rec), idx);
    }

    EdgeRange done_edges(const std::byte* rec, std::uint32_t rank, std::uint32_t idx) const {
        EdgeRange e;
        if constexpr (FIXED)
            goalx_fixed_done(d_, t_.rank_state(rank), u8(rec), idx, &e.count, &e.first);
        else goalx_interp_done(d_, t_.rank_state(rank), u8(rec), idx, &e.count, &e.first);
        return e;
    }

    EdgeRange start_edges(const std::byte* rec, std::uint32_t rank, std::uint32_t idx) const {
        EdgeRange e;
        if constexpr (FIXED)
            goalx_fixed_start(d_, t_.rank_state(rank), u8(rec), idx, &e.count, &e.first);
        else goalx_interp_start(d_, t_.rank_state(rank), u8(rec), idx, &e.count, &e.first);
        return e;
    }

    const char* name() const { return d_->name; }

  private:
    static const std::uint8_t* u8(const std::byte* p) {
        return reinterpret_cast<const std::uint8_t*>(p);
    }

    const TableDecoder<NodeProperties>& t_;
    const goalx_decoder_t* d_;
};

} // namespace goalx
