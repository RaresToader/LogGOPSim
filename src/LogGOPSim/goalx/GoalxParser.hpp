#pragma once

#include "goalx/GoalxDecoder.hpp"
#include "goalx/GoalxFileManager.hpp"
#include "goalx/GoalxSerializedGraph.hpp"

#include <cstdint>
#include <vector>

namespace goalx {

/* The graphs of all ranks. The file manager and the decoder must outlive the parser. */
template <Decoder D>
class Parser {
  public:
    using Schedules = std::vector<goalx::SerializedGraph<D>>;

    Parser(const GoalxFileManager& file_manager, const D& decoder) {
        schedules_.reserve(file_manager.num_ranks());
        for (std::uint32_t r = 0; r < file_manager.num_ranks(); r++) {
            schedules_.emplace_back(file_manager.ranks()[r], r, file_manager.schema(), decoder);
        }
    }

    const Schedules& schedules() const { return schedules_; }
    Schedules& schedules() { return schedules_; }

    /* The number of nodes of all ranks. */
    std::uint64_t num_nodes() const {
        std::uint64_t n = 0;
        for (const auto& s : schedules_) n += s.num_nodes();
        return n;
    }

    template <typename OutputNode>
    void GetExecutableNodes(std::vector<OutputNode>& out, std::uint32_t rank) {
        schedules_[rank].template GetExecutableNodes<OutputNode>(out);
    }

    void MarkNodeAsDone(std::uint32_t rank, std::uint32_t offset) {
        schedules_[rank].MarkNodeAsDone(offset);
    }

    void MarkNodeAsStarted(std::uint32_t rank, std::uint32_t offset) {
        schedules_[rank].MarkNodeAsStarted(offset);
    }

  private:
    Schedules schedules_;
};

} // namespace goalx
